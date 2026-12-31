/*
 * Buffer cache: hash of (dev, blkno), one LRU free list, write-behind
 * for delayed writes flushed by the syncer thread every few seconds.
 *
 * bcache_mtx covers the hash, the tree, the free and invalid lists, and
 * the B_BUSY/B_WANTED handshake: a busy buffer belongs to whoever set
 * B_BUSY, and others wait for it with msleep on bcache_mtx.  It is never
 * held across I/O or a memory wait: buffer data is allocated, and dirty
 * buffers written, with only B_BUSY held.  b_flags changes atomically
 * (BUF_SET/BUF_CLR), since biodone() sets B_DONE at interrupt time.
 * Counters are atomic so statistics can read them unlocked.
 */
#include <sys/systm.h>
#include <sys/malloc.h>
#include <sys/proc.h>
#include <sys/buf.h>
#include <sys/conf.h>
#include <sys/lock.h>
#include <sys/hash.h>
#include <sys/vnode.h>
#include <uvm/uvm_page.h>
#include <machine/bootinfo.h>

#define NBUFHASH	16384		/* power of two */
/*
 * Cap on cached buffers.  The byte budget (BUFMEM_FRAC) is the real limit;
 * at 2048 a 16 KiB-block FFS could cache only 32 MiB, so reading a 32 MiB
 * file twice missed on every block (LRU evicts what the next pass needs):
 * 180 MB/s "cached" reads.
 */
#define MAXBUFS		32768
#define BUFMEM_FRAC	8		/* cache data <= 1/8 of RAM */
#define BUFFREE_FRAC	16		/* only grow while > 1/16 of RAM is free */

static LIST_HEAD(, buf)	 bufhash[NBUFHASH];
/*
 * Every hashed buffer is also in this tree, ordered by (dev, blkno), so
 * bdiscard() finds the buffers overlapping a freed extent without a walk
 * of the whole free list (unlinking a 64 MiB file freed ~2000 extents and
 * walked 2000 buffers for each: 184 ms).  The
 * buffer address breaks ties: an invalidated buffer may still sit in the
 * hash next to a valid one for the same block.
 */
static int
bufcmp(struct buf *a, struct buf *b)
{
	if (a->b_dev != b->b_dev)
		return a->b_dev < b->b_dev ? -1 : 1;
	if (a->b_blkno != b->b_blkno)
		return a->b_blkno < b->b_blkno ? -1 : 1;
	if (a != b)
		return (uintptr_t)a < (uintptr_t)b ? -1 : 1;
	return 0;
}
RB_HEAD(buftree, buf);
RB_PROTOTYPE_STATIC(buftree, buf, b_rbnode, bufcmp)
RB_GENERATE_STATIC(buftree, buf, b_rbnode, bufcmp)
static struct buftree	 bufrb = RB_INITIALIZER(&bufrb);

/*
 * The delayed writes (B_DELWRI), in disk order: flushing goes over the
 * disk once, front to back, and adjacent blocks leave as one command.
 * A buffer stays here, busy, until its write is done, so a flush that
 * comes across somebody else's write in progress can wait for it.
 */
RB_HEAD(dirtytree, buf);
RB_PROTOTYPE_STATIC(dirtytree, buf, b_dnode, bufcmp)
RB_GENERATE_STATIC(dirtytree, buf, b_dnode, bufcmp)
static struct dirtytree	 dirtyrb = RB_INITIALIZER(&dirtyrb);

static LIST_HEAD(, buf)	 bufinval;	/* invalid buffers: no bucket */
static TAILQ_HEAD(freelist_head, buf) freelist = TAILQ_HEAD_INITIALIZER(freelist);
/* idle B_JOURNAL buffers: cached, but nobody may write or reuse them */
static struct freelist_head jlist = TAILQ_HEAD_INITIALIZER(jlist);
static int		 nbufs, ndirty;
static size_t		 bufbytes;	/* b_bufsize summed over all buffers */
extern int		 physmem;
static int		 bwrite_run(struct buf **, int);
static struct mutex	 bcache_mtx = MUTEX_INITIALIZER_FLAGS(IPL_HIGH,
			    "bcache", 0);
#define BC_ASSERT()	MUTEX_ASSERT_LOCKED(&bcache_mtx)
#define CNT_ADD(v, n)	__atomic_add_fetch(&(v), (n), __ATOMIC_RELAXED)
extern int		 pagedaemon_chan, uvm_freewait;	/* uvm_swap.c */

/*
 * FFS block numbers are multiples of 4 (fragments) or 32 (blocks), so a
 * plain "(dev * 31 + blkno) % n" used only a few of the buckets; mix all
 * bits with the kernel's seeded hassh64.
 */
static inline unsigned
bhash(dev_t dev, daddr_t blkno)
{
	return (unsigned)khash2((uint64_t)dev, (uint64_t)blkno) &
	    (NBUFHASH - 1);
}

void
bufinit(void)
{
	for (int i = 0; i < NBUFHASH; i++)
		LIST_INIT(&bufhash[i]);
}

static struct buf *
incore(dev_t dev, daddr_t blkno)
{
	struct buf *bp;

	BC_ASSERT();
	LIST_FOREACH(bp, &bufhash[bhash(dev, blkno)], b_hash)
		if (bp->b_dev == dev && bp->b_blkno == blkno &&
		    !(bp->b_flags & B_INVAL))
			return bp;
	return NULL;
}

static void
bremhash(struct buf *bp)
{
	BC_ASSERT();
	LIST_REMOVE(bp, b_hash);
	if (bp->b_inrb) {
		RB_REMOVE(buftree, &bufrb, bp);
		bp->b_inrb = 0;
	}
}

static void
bundirty(struct buf *bp)
{
	BC_ASSERT();
	if (bp->b_flags & B_DELWRI) {
		BUF_CLR(bp, B_DELWRI | B_LAZY);
		RB_REMOVE(dirtytree, &dirtyrb, bp);
		CNT_ADD(ndirty, -1);
	}
}

/* an idle buffer leaves whichever list it is on */
static void
bunlist(struct buf *bp)
{
	BC_ASSERT();
	if (bp->b_flags & B_JOURNAL)
		TAILQ_REMOVE(&jlist, bp, b_lru);
	else
		TAILQ_REMOVE(&freelist, bp, b_lru);
}

static void
bunjournal(struct buf *bp)
{
	BC_ASSERT();
	if (bp->b_flags & B_JOURNAL) {
		BUF_CLR(bp, B_JOURNAL);
		bp->b_jlen = 0;
	}
}

/*
 * bp is busy and dirty: also take the idle dirty buffers right behind it
 * on the disk, up to MAXRUN bytes.  Returns the number in run[].
 */
static int
bgather(struct buf *bp, struct buf **run)
{
	size_t len = bp->b_bcount, off, dl, noff, ndl;
	int n = 1;

	BC_ASSERT();
	run[0] = bp;
	buf_dirty(bp, &off, &dl);
	while (n < MAXRUNBUFS) {
		struct buf *nb = RB_NEXT(dirtytree, &dirtyrb, bp);

		if (nb == NULL || nb->b_dev != bp->b_dev ||
		    nb->b_blkno != bp->b_blkno + (daddr_t)btodb(bp->b_bcount) ||
		    (nb->b_flags & (B_BUSY | B_INVAL)) ||
		    len + nb->b_bcount > MAXRUN)
			break;
		/* much unchanged data between the two: a command for each */
		buf_dirty(nb, &noff, &ndl);
		if (bp->b_bcount - (off + dl) + noff > 8192)
			break;
		off = noff;
		dl = ndl;
		TAILQ_REMOVE(&freelist, nb, b_lru);
		BUF_SET(nb, B_BUSY);
		len += nb->b_bcount;
		run[n++] = bp = nb;
	}
	return n;
}

/*
 * Buffer data is whole buddy blocks, 2^order pages, and b_bufsize is the
 * block's real size.  malloc() put a 16-byte header in front of large
 * requests, so every 16 KiB FFS block took a 32 KiB block and the cache
 * used twice the memory its budget counted.
 */
static int
bdata_order(size_t size)
{
	int o = 0;
	while (((size_t)PAGE_SIZE << o) < size)
		o++;
	return o;
}

/*
 * The page at byte off of a busy buffer, with a reference: page faults
 * map it into processes (vop_getpages), read-only and copy-on-write.
 * From the first time on the data is single pages, each counted.  The
 * buffer may go before the mappings and the other way round; memory with
 * mappings left is never filled with another block (getnewbuf).
 */
paddr_t
buf_page(struct buf *bp, size_t off)
{
	paddr_t pa = DMAP_TO_PHYS(bp->b_data);

	if (!bp->b_mapped) {
		uvm_pages_split(pa, bdata_order(bp->b_bufsize));
		bp->b_mapped = 1;
	}
	uvm_page_ref(pa + off);
	return pa + off;
}

/* Returns the pages that went back to the allocator. */
static size_t
bdata_free(struct buf *bp)
{
	size_t n = bp->b_bufsize / PAGE_SIZE, freed = 0;
	paddr_t pa;

	if (n == 0)
		return 0;
	pa = DMAP_TO_PHYS(bp->b_data);
	if (bp->b_mapped) {
		for (size_t i = 0; i < n; i++)
			freed += uvm_page_unref(pa + i * PAGE_SIZE) == 0;
		bp->b_mapped = 0;
	} else {
		uvm_pages_free(pa, bdata_order(bp->b_bufsize));
		freed = n;
	}
	CNT_ADD(bufbytes, -bp->b_bufsize);
	bp->b_data = NULL;
	bp->b_bufsize = 0;
	return freed;
}

static void
bsetsize(struct buf *bp, size_t size)
{
	if (bp->b_bufsize < size) {
		int o = bdata_order(size);
		paddr_t pa;

		bdata_free(bp);
		for (int t = 0; (pa = uvm_pages_alloc(o, 0)) == 0; t++) {
			/* clean buffers go first, then the pagedaemon */
			if (buf_shrink((size_t)1 << o) == 0)
				wakeup(&pagedaemon_chan);
			if (t == 600)
				panic("bio: no memory for a %zu-byte buffer", size);
			tsleep(&uvm_freewait, 0, "bufmem", hz / 10);
		}
		bp->b_data = (void *)PHYS_TO_DMAP(pa);
		bp->b_bufsize = (size_t)PAGE_SIZE << o;
		CNT_ADD(bufbytes, bp->b_bufsize);
	}
	bp->b_bcount = size;
}

/*
 * Free idle clean buffers, oldest first, until npages pages are back with
 * the page allocator; never below BUFMIN_BYTES of cache.  Called by the
 * pagedaemon under memory pressure (the cache otherwise only grows while
 * memory is plentiful and then keeps what it has) and by bsetsize.
 * Returns the pages freed.
 */
#define BUFMIN_BYTES	(8UL << 20)
size_t
buf_shrink(size_t npages)
{
	struct buf *bp, *nbp;
	size_t freed = 0;

	mtx_enter(&bcache_mtx);
	for (bp = TAILQ_FIRST(&freelist); bp != NULL && freed < npages &&
	    bufbytes > BUFMIN_BYTES; bp = nbp) {
		nbp = TAILQ_NEXT(bp, b_lru);
		if (bp->b_flags & (B_BUSY | B_DELWRI | B_WANTED))
			continue;
		TAILQ_REMOVE(&freelist, bp, b_lru);
		bremhash(bp);
		freed += bdata_free(bp);	/* no sleep */
		CNT_ADD(nbufs, -1);
		free(bp, M_DEVBUF, sizeof(*bp));
	}
	mtx_leave(&bcache_mtx);
	return freed;
}

/*
 * Take a clean or flushed buffer off the free list, or make a new one.
 * Called and returns without bcache_mtx; the buffer comes back B_BUSY,
 * B_INVAL, on bufinval, with room for size bytes.
 */
static struct buf *
getnewbuf(size_t size)
{
	struct buf *bp;

	mtx_enter(&bcache_mtx);
	for (;;) {
		/*
		 * Grow the cache while it is under its share of RAM and
		 * memory is not tight; past that, recycle the LRU buffer.
		 * MAXBUFS alone allowed 2048 bufs of up to 64 KiB (128 MiB
		 * at FFS bsize), which ran low-memory machines out of
		 * pages during swap I/O.  With nothing on the free list a
		 * new buffer is made regardless, as before.
		 */
		size_t budget = (size_t)physmem * PAGE_SIZE / BUFMEM_FRAC;
		int grow = nbufs < MAXBUFS && bufbytes + size <= budget &&
		    uvm_page_nfree() > (size_t)physmem / BUFFREE_FRAC;

		if (grow || TAILQ_EMPTY(&freelist)) {
			mtx_leave(&bcache_mtx);
			bp = malloc(sizeof(*bp), M_DEVBUF, M_WAITOK | M_ZERO);
			bp->b_flags = B_BUSY | B_INVAL;
			mtx_enter(&bcache_mtx);
			CNT_ADD(nbufs, 1);
			LIST_INSERT_HEAD(&bufinval, bp, b_hash);
			mtx_leave(&bcache_mtx);
			bsetsize(bp, size);
			return bp;
		}
		bp = TAILQ_FIRST(&freelist);
		TAILQ_REMOVE(&freelist, bp, b_lru);
		BUF_SET(bp, B_BUSY);
		if (bp->b_flags & B_DELWRI) {
			struct buf *run[MAXRUNBUFS];
			int n = bgather(bp, run);

			mtx_leave(&bcache_mtx);
			bwrite_run(run, n);	/* releases them; try again */
			sched_pause();
			mtx_enter(&bcache_mtx);
			continue;
		}
		bremhash(bp);
		LIST_INSERT_HEAD(&bufinval, bp, b_hash);
		bp->b_flags = B_BUSY | B_INVAL;
		bp->b_error = 0;
		mtx_leave(&bcache_mtx);
		if (bp->b_mapped)	/* a process may still see the old data */
			bdata_free(bp);
		bsetsize(bp, size);
		return bp;
	}
}

/*
 * A busy, valid buffer gets longer where it is: its contents stay, the new
 * part is zeroes.  For a file's last fragments (ffs_realloccg); through
 * getblk() the block was written, dropped and read again for every few
 * bytes appended, and the new part held whatever was on the disk.
 */
void
bgrow(struct buf *bp, size_t size)
{
	size_t have = bp->b_bcount;

	KASSERT((bp->b_flags & (B_BUSY | B_DONE)) == (B_BUSY | B_DONE));
	if (size <= have)
		return;
	if (bp->b_bufsize < size) {
		struct buf old = { .b_data = bp->b_data,
		    .b_bufsize = bp->b_bufsize, .b_mapped = bp->b_mapped };

		/* bsetsize() may sleep; bp stays busy, so nobody looks */
		bp->b_data = NULL;
		bp->b_bufsize = 0;
		bp->b_mapped = 0;
		bsetsize(bp, size);
		memcpy(bp->b_data, old.b_data, have);
		bdata_free(&old);
	}
	bp->b_bcount = size;
	memset((char *)bp->b_data + have, 0, size - have);
}

/* A new buffer becomes the (still empty) cached copy of a block. */
static void
bassign(struct buf *bp, dev_t dev, daddr_t blkno)
{
	BC_ASSERT();
	bremhash(bp);
	bp->b_dev = dev;
	bp->b_blkno = blkno;
	bp->b_flags = B_BUSY;
	LIST_INSERT_HEAD(&bufhash[bhash(dev, blkno)], bp, b_hash);
	RB_INSERT(buftree, &bufrb, bp);
	bp->b_inrb = 1;
}

struct buf *
getblk(dev_t dev, daddr_t blkno, size_t size)
{
	struct buf *bp, *nbp = NULL;

	mtx_enter(&bcache_mtx);
	for (;;) {
		if ((bp = incore(dev, blkno)) != NULL) {
			if (bp->b_flags & B_BUSY) {
				BUF_SET(bp, B_WANTED);
				msleep(bp, &bcache_mtx, 0, "getblk", 0);
				continue;
			}
			bunlist(bp);
			BUF_SET(bp, B_BUSY);
			mtx_leave(&bcache_mtx);
			if (nbp != NULL)	/* lost a race: give it back */
				brelse(nbp);
			if (bp->b_bcount != size && (bp->b_flags & B_JOURNAL)) {
				/* may not be written yet: resize in place */
				if (size > bp->b_bcount)
					bgrow(bp, size);
				bp->b_bcount = size;
			} else if (bp->b_bcount != size) {
				/* size changed (FFS fragments): flush, redo */
				if (bp->b_flags & B_DELWRI) {
					bwrite(bp);
					nbp = NULL;
					mtx_enter(&bcache_mtx);
					continue;
				}
				BUF_CLR(bp, B_DONE);
				if (bp->b_mapped)	/* read again: elsewhere */
					bdata_free(bp);
				bsetsize(bp, size);
			}
			return bp;
		}
		if (nbp == NULL) {
			/* a new buffer sleeps for memory: find it unlocked */
			mtx_leave(&bcache_mtx);
			nbp = getnewbuf(size);
			mtx_enter(&bcache_mtx);
			continue;	/* someone may have made ours meanwhile */
		}
		bp = nbp;
		bassign(bp, dev, blkno);
		mtx_leave(&bcache_mtx);
		return bp;
	}
}

/* As getblk, but only if the block is not cached (or busy): never waits
 * for another buffer, so it may be called with some held. */
static struct buf *
getblk_new(dev_t dev, daddr_t blkno, size_t size)
{
	struct buf *bp;

	mtx_enter(&bcache_mtx);
	bp = incore(dev, blkno);
	mtx_leave(&bcache_mtx);
	if (bp != NULL)
		return NULL;
	bp = getnewbuf(size);
	mtx_enter(&bcache_mtx);
	if (incore(dev, blkno) != NULL) {	/* someone was faster */
		mtx_leave(&bcache_mtx);
		brelse(bp);
		return NULL;
	}
	bassign(bp, dev, blkno);
	mtx_leave(&bcache_mtx);
	return bp;
}

struct buf *
geteblk(size_t size)
{
	struct buf *bp = getnewbuf(size);
	bp->b_flags = B_BUSY | B_INVAL;
	return bp;
}

/* Whatever dev (NODEV: any device) was given is on stable storage. */
static int
bdev_flush(dev_t dev)
{
	int err = 0, e;

	for (int m = 0; m < NBDEV; m++) {
		const struct bdevsw *bs = bdevsw[m];

		if (bs != NULL && bs->d_flush != NULL &&
		    (dev == NODEV || (int)major(dev) == m) &&
		    (e = bs->d_flush(dev)) != 0)
			err = e;
	}
	return err;
}

/* Hand to the driver; completion arrives through biodone(). */
void
bstrategy(struct buf *bp)
{
	const struct bdevsw *bs = bdevsw_lookup(bp->b_dev);

	BUF_CLR(bp, B_DONE | B_ERROR);
	bp->b_error = 0;
	bp->b_resid = bp->b_bcount;
	if (bs == NULL || bs->d_strategy == NULL) {
		bp->b_error = ENXIO;
		BUF_SET(bp, B_ERROR);
		biodone(bp);
		return;
	}
	bs->d_strategy(bp);
}

/* The same for n adjacent buffers, all reads or all writes. */
void
bstrategy_run(struct buf **run, int n)
{
	const struct bdevsw *bs = bdevsw_lookup(run[0]->b_dev);

	if (n == 1 || bs == NULL || bs->d_strategyv == NULL) {
		for (int i = 0; i < n; i++)
			bstrategy(run[i]);
		return;
	}
	for (int i = 0; i < n; i++) {
		BUF_CLR(run[i], B_DONE | B_ERROR);
		run[i]->b_error = 0;
		run[i]->b_resid = run[i]->b_bcount;
	}
	bs->d_strategyv(run, n);
}

static int
bio_isdone(const void *arg)
{
	const struct buf *bp = arg;

	return (__atomic_load_n(&bp->b_flags, __ATOMIC_ACQUIRE) & B_DONE) != 0;
}

int
biowait(struct buf *bp)
{
	/* biodone may run on another CPU between the check and the sleep */
	while (!bio_isdone(bp))
		tsleep_unless(bp, 0, "biowait", hz, bio_isdone, bp);
	return (bp->b_flags & B_ERROR) ? (bp->b_error ? bp->b_error : EIO) : 0;
}

void
biodone(struct buf *bp)
{
	/* once B_DONE is set, a waiter may already have given bp to another */
	int async = bp->b_flags & B_ASYNC;

	BUF_SET(bp, B_DONE);	/* release: the contents are in place */
	if (async) {
		BUF_CLR(bp, B_READ);
		brelse(bp);	/* read-ahead: nobody waits */
	}
	else
		wakeup(bp);
}

int
bread(dev_t dev, daddr_t blkno, size_t size, struct buf **bpp)
{
	struct buf *bp = getblk(dev, blkno, size);
	int err = 0;

	if (!(bp->b_flags & B_DONE) || (bp->b_flags & B_ERROR)) {
		BUF_SET(bp, B_READ);
		BUF_CLR(bp, B_ASYNC);
		bstrategy(bp);
		err = biowait(bp);
		BUF_CLR(bp, B_READ);
	}
	*bpp = bp;
	return err;
}

/*
 * bp came from getblk() without its contents (no B_DONE).  Read it and,
 * in the same command, up to `more' blocks of the same size behind it:
 * the caller knows they belong to the same file.  Those are left in the
 * cache; blocks already cached end the run.  bp stays with the caller.
 */
int
bread_more(struct buf *bp, int more)
{
	struct buf *run[MAXRUNBUFS];
	int n = 1, err;

	run[0] = bp;
	more = MIN(more, (int)MIN(MAXRUNBUFS, MAXRUN / bp->b_bcount) - 1);
	while (n <= more) {
		struct buf *nb = getblk_new(bp->b_dev, bp->b_blkno +
		    n * (daddr_t)btodb(bp->b_bcount), bp->b_bcount);
		if (nb == NULL)
			break;
		run[n++] = nb;
	}
	for (int i = 0; i < n; i++) {
		BUF_SET(run[i], B_READ);
		BUF_CLR(run[i], B_ASYNC);
	}
	bstrategy_run(run, n);
	for (int i = 1; i < n; i++) {
		biowait(run[i]);	/* a failed one is dropped by brelse */
		BUF_CLR(run[i], B_READ);
		brelse(run[i]);
	}
	err = biowait(bp);
	BUF_CLR(bp, B_READ);
	return err;
}

/*
 * Requests somebody else hands to the disk, so that the next piece of a
 * file is on its way while this one is being copied: strategy routines
 * return only when the data is there.  Runs of B_ASYNC buffers release
 * themselves, others have a waiter in biowait().
 */
#define NRAQ	8
static struct {
	struct buf	*run[MAXRUNBUFS];
	int		 n;
} raq[NRAQ];
static u_int		 raq_in, raq_out;	/* counts; [out] is under way */
static int		 raq_on, raq_waiters;
static struct mutex	 raq_mtx = MUTEX_INITIALIZER(IPL_BIO);

static void
readahead_thread(void *arg)
{
	mtx_enter(&raq_mtx);
	raq_on = 1;
	for (;;) {
		while (raq_in == raq_out)
			msleep(&raq_in, &raq_mtx, 0, "readahead", 0);
		u_int i = raq_out % NRAQ;

		mtx_leave(&raq_mtx);
		bstrategy_run(raq[i].run, raq[i].n);
		mtx_enter(&raq_mtx);
		raq_out++;
		if (raq_waiters)
			wakeup(&raq_out);
	}
}

/* Returns 0 if there is no room: do it yourself. */
int
bstrategy_async(struct buf **run, int n)
{
	int ok = 0;

	mtx_enter(&raq_mtx);
	if (raq_on && raq_in - raq_out < NRAQ && n <= MAXRUNBUFS) {
		memcpy(raq[raq_in % NRAQ].run, run, n * sizeof(run[0]));
		raq[raq_in % NRAQ].n = n;
		raq_in++;
		wakeup(&raq_in);
		ok = 1;
	}
	mtx_leave(&raq_mtx);
	return ok;
}

/* Whatever is queued now has been read. */
static void
readahead_drain(void)
{
	mtx_enter(&raq_mtx);
	u_int upto = raq_in;

	while ((int)(upto - raq_out) > 0) {
		raq_waiters++;
		msleep(&raq_out, &raq_mtx, 0, "radrain", 0);
		raq_waiters--;
	}
	mtx_leave(&raq_mtx);
}

/* Start reading n adjacent blocks into the cache; does not wait for them. */
void
bread_ahead(dev_t dev, daddr_t blkno, size_t size, int n)
{
	struct buf *run[MAXRUNBUFS];
	int k = 0;

	n = MIN(n, (int)MIN(MAXRUNBUFS, MAXRUN / size));
	if (!raq_on || raq_in - raq_out >= NRAQ)
		return;			/* a hint; looked at again below */
	while (k < n) {
		struct buf *bp = getblk_new(dev, blkno +
		    k * (daddr_t)btodb(size), size);

		if (bp == NULL)
			break;
		BUF_SET(bp, B_READ | B_ASYNC);
		run[k++] = bp;
	}
	if (k > 0 && !bstrategy_async(run, k))
		for (int i = 0; i < k; i++) {
			BUF_CLR(run[i], B_READ);
			BUF_SET(run[i], B_INVAL);
			brelse(run[i]);
		}
}

/*
 * Write n busy, adjacent buffers and release them.  They stay B_DELWRI
 * until the data is out: see dirtyrb.
 */
static int
bwrite_run(struct buf **run, int n)
{
	int err = 0, e;

	for (int i = 0; i < n; i++)
		BUF_CLR(run[i], B_READ | B_ASYNC);
	bstrategy_run(run, n);
	for (int i = 0; i < n; i++) {
		struct buf *bp = run[i];

		/* delayed writes have no caller to tell: never silent */
		if ((e = biowait(bp)) != 0) {
			err = e;
			printf("bio: write error %d, dev %#x blk %lld size %ld\n",
			    e, (unsigned)bp->b_dev, (long long)bp->b_blkno,
			    (long)bp->b_bcount);
		}
		if (bp->b_flags & B_DELWRI) {
			mtx_enter(&bcache_mtx);
			bundirty(bp);
			mtx_leave(&bcache_mtx);
		}
		brelse(bp);
	}
	return err;
}

int
bwrite(struct buf *bp)
{
	if (bp->b_flags & B_JOURNAL) {	/* the caller means now */
		mtx_enter(&bcache_mtx);
		bunjournal(bp);
		mtx_leave(&bcache_mtx);
	}
	bp->b_doff = 0;		/* the caller may have changed any of it */
	bp->b_dend = bp->b_bcount;
	return bwrite_run(&bp, 1);
}

void
bawrite(struct buf *bp)
{
	/* kept synchronous for robustness; the syncer batches anyway */
	bwrite(bp);
}

static void
bdirty(struct buf *bp, size_t off, size_t len, int lazy)
{
	if (bp->b_flags & B_JOURNAL) {
		/* goes home after the journal, all of it */
	} else if (!(bp->b_flags & B_DELWRI)) {
		bp->b_doff = off;
		bp->b_dend = off + len;
		mtx_enter(&bcache_mtx);
		BUF_SET(bp, B_DELWRI | lazy);
		RB_INSERT(dirtytree, &dirtyrb, bp);
		CNT_ADD(ndirty, 1);
		mtx_leave(&bcache_mtx);
	} else {
		bp->b_doff = MIN(bp->b_doff, off);
		bp->b_dend = MAX(bp->b_dend, off + len);
		if (!lazy)
			BUF_CLR(bp, B_LAZY);
	}
	BUF_SET(bp, B_DONE);
	brelse(bp);
}

void
bdwrite(struct buf *bp)
{
	bdirty(bp, 0, bp->b_bcount, 0);
}

/* Only len bytes at off differ from what bread() gave (or the last write). */
void
bdwrite_part(struct buf *bp, size_t off, size_t len)
{
	bdirty(bp, off, len, 0);
}

/* What fsck works out again anyway: fsync() leaves it for the syncer. */
void
bdwrite_lazy(struct buf *bp)
{
	bdirty(bp, 0, bp->b_bcount, B_LAZY);
}

/* Give a busy buffer back (any context: biodone calls it for B_ASYNC). */
void
brelse(struct buf *bp)
{
	int wanted;

	if (bp->b_flags & B_ERROR) {
		/* don't keep failed contents around */
		BUF_SET(bp, B_INVAL);
		BUF_CLR(bp, B_DONE);
	}
	mtx_enter(&bcache_mtx);
	if (bp->b_flags & B_INVAL) {
		/* an invalidated buffer has nothing left to write */
		bundirty(bp);
		bunjournal(bp);
		bremhash(bp);
		LIST_INSERT_HEAD(&bufinval, bp, b_hash);
		bp->b_dev = NODEV;
		TAILQ_INSERT_HEAD(&freelist, bp, b_lru);
	} else if (bp->b_flags & B_JOURNAL)
		TAILQ_INSERT_TAIL(&jlist, bp, b_lru);
	else
		TAILQ_INSERT_TAIL(&freelist, bp, b_lru);
	wanted = __atomic_fetch_and(&bp->b_flags,
	    ~(B_BUSY | B_WANTED | B_ASYNC), __ATOMIC_ACQ_REL) & B_WANTED;
	if (wanted)
		wakeup(bp);	/* the waiter looks again under bcache_mtx */
	mtx_leave(&bcache_mtx);
}

/* The first dirty buffer at or behind blkno of dev, in disk order. */
static struct buf *
dirty_from(dev_t dev, daddr_t blkno)
{
	struct buf key, *bp;

	/* one block early: addresses break ties between equal keys */
	key.b_dev = dev;
	key.b_blkno = blkno - 1;
	bp = RB_NFIND(dirtytree, &dirtyrb, &key);
	while (bp != NULL && bp->b_dev == dev && bp->b_blkno < blkno)
		bp = RB_NEXT(dirtytree, &dirtyrb, bp);
	return bp;
}

/*
 * Write the dirty buffers of dev (NODEV: all) in one pass over the disk,
 * then empty the device's write cache.  On return everything that was
 * dirty is on stable storage, including blocks the syncer or a reader
 * short of buffers was writing at the time: fsync() depends on that, so
 * a busy one is waited for.  Its holder can't be waiting for us: fsync
 * holds the mount lock exclusively, and the others hold no lock.
 */
static int
bflush1(dev_t dev, int lazytoo)
{
	struct buf *run[MAXRUNBUFS], *bp;
	dev_t cdev = dev;
	daddr_t cblk = 0;
	int n, err = 0, e, first = dev == NODEV;

	mtx_enter(&bcache_mtx);
	for (;;) {
		bp = first ? RB_MIN(dirtytree, &dirtyrb) :
		    dirty_from(cdev, cblk);
		if (bp == NULL || (dev != NODEV && bp->b_dev != dev))
			break;
		first = 0;
		cdev = bp->b_dev;
		cblk = bp->b_blkno;
		if (!lazytoo && (bp->b_flags & B_LAZY)) {
			cblk++;
			continue;
		}
		if (bp->b_flags & B_BUSY) {
			BUF_SET(bp, B_WANTED);
			msleep(bp, &bcache_mtx, 0, "bflush", 0);
			continue;	/* gone, or dirty again: look */
		}
		TAILQ_REMOVE(&freelist, bp, b_lru);
		BUF_SET(bp, B_BUSY);
		n = bgather(bp, run);
		cblk = run[n - 1]->b_blkno + 1;
		mtx_leave(&bcache_mtx);
		if ((e = bwrite_run(run, n)) != 0)
			err = e;
		sched_pause();
		mtx_enter(&bcache_mtx);
	}
	mtx_leave(&bcache_mtx);
	if ((e = bdev_flush(dev)) != 0)
		err = e;
	return err;
}

int
bflush(dev_t dev)
{
	return bflush1(dev, 1);
}

int
bflush_fsync(dev_t dev)
{
	return bflush1(dev, 0);
}

/*
 * An idle buffer (on the free list, not busy) whose contents are no
 * longer wanted: out of the hash and the tree, to the front of the free
 * list to be reused first, as brelse does with an invalid buffer.  Left
 * hashed, it stayed in the bucket and tree of a block FFS soon reuses,
 * so every create + unlink cycle added one dead entry to the walks for
 * that block (2000 cycles: create/4K/unlink 60 -> 1000 us, until reboot).
 */
static void
binvalidate(struct buf *bp)
{
	BC_ASSERT();
	bundirty(bp);
	BUF_SET(bp, B_INVAL);
	bremhash(bp);
	LIST_INSERT_HEAD(&bufinval, bp, b_hash);
	bp->b_dev = NODEV;
	bunlist(bp);
	bunjournal(bp);
	TAILQ_INSERT_HEAD(&freelist, bp, b_lru);
}

void
binval(dev_t dev)
{
	struct buf *bp, *nbp;

	readahead_drain();
	mtx_enter(&bcache_mtx);
	TAILQ_FOREACH_SAFE(bp, &freelist, b_lru, nbp)
		if (bp->b_dev == dev && !(bp->b_flags & (B_DELWRI | B_INVAL)))
			binvalidate(bp);
	mtx_leave(&bcache_mtx);
}

/*
 * Forget cached data for a freed extent, dirty or not, so a stale
 * write-back can never land on a block that has been reallocated.
 */
void
bdiscard(dev_t dev, daddr_t blkno, size_t size)
{
	daddr_t end = blkno + (daddr_t)(size / DEV_BSIZE);
	struct buf key, *bp, *nbp;

	/* a buffer is at most MAXBSIZE: none starting earlier can overlap */
	key.b_dev = dev;
	key.b_blkno = blkno - btodb(MAXBSIZE);
	mtx_enter(&bcache_mtx);
again:
	bp = RB_NFIND(buftree, &bufrb, &key);
	for (; bp != NULL && bp->b_dev == dev && bp->b_blkno < end; bp = nbp) {
		nbp = RB_NEXT(buftree, &bufrb, bp);
		daddr_t bend = bp->b_blkno + (daddr_t)(bp->b_bcount / DEV_BSIZE);
		if (bend <= blkno || (bp->b_flags & B_INVAL))
			continue;
		if ((bp->b_flags & B_BUSY) &&
		    (bp->b_flags & (B_DELWRI | B_ASYNC))) {
			/*
			 * Being written (the syncer).  Wait: once the block
			 * is someone else's, that write could land on top
			 * of the new owner's.  Or being read ahead: it would
			 * stay in the cache with what the block was.
			 */
			BUF_SET(bp, B_WANTED);
			msleep(bp, &bcache_mtx, 0, "bdisc", 0);
			goto again;
		}
		if (!(bp->b_flags & B_BUSY))
			binvalidate(bp);
	}
	mtx_leave(&bcache_mtx);
}

/* Changed metadata of a journaled file system. */
void
bdwrite_journal(struct buf *bp)
{
	mtx_enter(&bcache_mtx);
	bundirty(bp);
	BUF_SET(bp, B_JOURNAL | B_DONE);
	bp->b_jlen = bp->b_bcount;
	mtx_leave(&bcache_mtx);
	brelse(bp);
}

/*
 * Up to max of dev's journaled buffers, busy, for the caller to copy and
 * give to bj_done().  Returns how many.
 */
int
bj_collect(dev_t dev, struct buf **vec, int max)
{
	struct buf *bp, *nbp;
	int n = 0;

	mtx_enter(&bcache_mtx);
	TAILQ_FOREACH_SAFE(bp, &jlist, b_lru, nbp) {
		if (n == max)
			break;
		if (bp->b_dev != dev)
			continue;
		TAILQ_REMOVE(&jlist, bp, b_lru);
		BUF_SET(bp, B_BUSY);
		vec[n++] = bp;
	}
	mtx_leave(&bcache_mtx);
	return n;
}

void
bj_done(struct buf *bp)
{
	mtx_enter(&bcache_mtx);
	bunjournal(bp);
	mtx_leave(&bcache_mtx);
	bdwrite(bp);
}

/* Bytes of dev waiting for the journal (idle buffers). */
size_t
bj_bytes(dev_t dev)
{
	struct buf *bp;
	size_t n = 0;

	mtx_enter(&bcache_mtx);
	TAILQ_FOREACH(bp, &jlist, b_lru)
		if (bp->b_dev == dev)
			n += bp->b_jlen;
	mtx_leave(&bcache_mtx);
	return n;
}

/*
 * Write n busy buffers, adjacent on the disk, and drop them from the cache:
 * the journal, which is only read after a crash.
 */
int
bwrite_through(struct buf **run, int n)
{
	int err = 0, e;

	for (int i = 0; i < n; i++)
		BUF_CLR(run[i], B_READ | B_ASYNC);
	bstrategy_run(run, n);
	for (int i = 0; i < n; i++) {
		if ((e = biowait(run[i])) != 0)
			err = e;
		BUF_SET(run[i], B_INVAL);
		brelse(run[i]);
	}
	return err;
}

void
bufsync(void)
{
	bflush(NODEV);
}

/* Write dirty buffers every 5 seconds (BSD's "update"/syncer). */
static void
syncer(void *arg)
{
	/* bwrite: bcache_mtx, then the disk layer's own locks */
	for (;;) {
		static int chan;
		tsleep(&chan, 0, "syncer", 5 * hz);
		vfs_commit_journals();
		if (ndirty)
			bufsync();
	}
}

void
syncer_start(void)
{
	kthread_create(syncer, NULL, "syncer");
	/* it only starts requests, and somebody waits for each of them */
	kthread_create(readahead_thread, NULL, "readahead")->p_p->ps_nice = -20;
}

/*
 * Write all delayed writes, then free every idle clean buffer: the cache
 * starts empty again.  For leak hunting (kern.memstat MEMSTAT_DRAIN), so
 * that a soak can tell the cache filling up from memory that is really
 * gone.  Only buffers on the free list (not B_BUSY) are touched; a
 * thread waiting for a busy buffer looks it up again after waking.
 * Returns the number freed.
 */
int
buf_drain(void)
{
	struct buf *bp, *nbp;
	int n = 0;

	bflush(NODEV);		/* may sleep; the list is walked after it */
	mtx_enter(&bcache_mtx);
	for (bp = TAILQ_FIRST(&freelist); bp != NULL; bp = nbp) {
		nbp = TAILQ_NEXT(bp, b_lru);
		if (bp->b_flags & (B_BUSY | B_DELWRI | B_WANTED))
			continue;
		TAILQ_REMOVE(&freelist, bp, b_lru);
		bremhash(bp);
		CNT_ADD(nbufs, -1);
		bdata_free(bp);
		free(bp, M_DEVBUF, sizeof(*bp));
		n++;
	}
	mtx_leave(&bcache_mtx);
	return n;
}

size_t
buf_stats(char *buf, size_t len)
{
	return snprintf(buf, len, "bufcache bufs %d dirty %d bytes %zu\n",
	    nbufs, ndirty, bufbytes);
}

/* vfs.generic.bcachestat for top(1): buffers, pages, dirty buffers */
void
buf_bcstats(int64_t *nb, int64_t *pages, int64_t *dirty)
{
	*nb = nbufs;
	*pages = bufbytes / PAGE_SIZE;
	*dirty = ndirty;
}
