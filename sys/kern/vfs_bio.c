/*
 * Buffer cache: hash of (dev, blkno), one LRU free list, write-behind
 * for delayed writes flushed by the syncer thread every few seconds.
 * The giant lock serialises users; drivers complete buffers with
 * biodone() from interrupt context, which only touches b_flags and
 * wakes sleepers.
 */
#include <sys/systm.h>
#include <sys/malloc.h>
#include <sys/proc.h>
#include <sys/buf.h>
#include <sys/conf.h>
#include <sys/lock.h>
#include <sys/hash.h>
#include <uvm/uvm_page.h>

#define NBUFHASH	1024		/* power of two */
#define MAXBUFS		2048		/* cap on cached buffers */
#define BUFMEM_FRAC	8		/* cache data <= 1/8 of RAM */
#define BUFFREE_FRAC	16		/* only grow while > 1/16 of RAM is free */

static LIST_HEAD(, buf)	 bufhash[NBUFHASH];
/*
 * Every hashed buffer is also in this tree, ordered by (dev, blkno), so
 * bdiscard() finds the buffers overlapping a freed extent without a walk
 * of the whole free list (unlinking a 64 MiB file freed ~2000 extents and
 * walked 2000 buffers for each: 184 ms under the giant lock).  The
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

static LIST_HEAD(, buf)	 bufinval;	/* invalid buffers: no bucket */
static TAILQ_HEAD(, buf) freelist = TAILQ_HEAD_INITIALIZER(freelist);
static int		 nbufs, ndirty;
static size_t		 bufbytes;	/* b_bufsize summed over all buffers */
extern int		 physmem;
static struct spinlock	 biolock;	/* b_flags vs. interrupt completion */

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

	LIST_FOREACH(bp, &bufhash[bhash(dev, blkno)], b_hash)
		if (bp->b_dev == dev && bp->b_blkno == blkno &&
		    !(bp->b_flags & B_INVAL))
			return bp;
	return NULL;
}

static void
bremhash(struct buf *bp)
{
	LIST_REMOVE(bp, b_hash);
	if (bp->b_inrb) {
		RB_REMOVE(buftree, &bufrb, bp);
		bp->b_inrb = 0;
	}
}

static void
bsetsize(struct buf *bp, size_t size)
{
	if (bp->b_bufsize < size) {
		free(bp->b_data, M_DEVBUF, bp->b_bufsize);
		bufbytes -= bp->b_bufsize;
		bp->b_data = malloc(size, M_DEVBUF, M_WAITOK);
		bp->b_bufsize = size;
		bufbytes += size;
	}
	bp->b_bcount = size;
}

/* Take a clean or flushed buffer off the free list, or make a new one. */
static struct buf *
getnewbuf(size_t size)
{
	struct buf *bp;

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
			bp = malloc(sizeof(*bp), M_DEVBUF, M_WAITOK | M_ZERO);
			nbufs++;
			bp->b_flags = B_BUSY | B_INVAL;
			LIST_INSERT_HEAD(&bufinval, bp, b_hash);
			bsetsize(bp, size);
			return bp;
		}
		bp = TAILQ_FIRST(&freelist);
		TAILQ_REMOVE(&freelist, bp, b_lru);
		bp->b_flags |= B_BUSY;
		if (bp->b_flags & B_DELWRI) {
			bwrite(bp);	/* releases it; try again */
			continue;
		}
		bremhash(bp);
		LIST_INSERT_HEAD(&bufinval, bp, b_hash);
		bp->b_flags = B_BUSY | B_INVAL;
		bp->b_error = 0;
		bsetsize(bp, size);
		return bp;
	}
}

struct buf *
getblk(dev_t dev, daddr_t blkno, size_t size)
{
	struct buf *bp;

	for (;;) {
		if ((bp = incore(dev, blkno)) != NULL) {
			if (bp->b_flags & B_BUSY) {
				bp->b_flags |= B_WANTED;
				tsleep(bp, 0, "getblk", 0);
				continue;
			}
			TAILQ_REMOVE(&freelist, bp, b_lru);
			bp->b_flags |= B_BUSY;
			if (bp->b_bcount != size) {
				/* size changed (FFS fragments): flush, redo */
				if (bp->b_flags & B_DELWRI) {
					bwrite(bp);
					continue;
				}
				bp->b_flags &= ~B_DONE;
				bsetsize(bp, size);
			}
			return bp;
		}
		bp = getnewbuf(size);
		bremhash(bp);
		bp->b_dev = dev;
		bp->b_blkno = blkno;
		bp->b_flags = B_BUSY;
		LIST_INSERT_HEAD(&bufhash[bhash(dev, blkno)], bp, b_hash);
		RB_INSERT(buftree, &bufrb, bp);
		bp->b_inrb = 1;
		return bp;
	}
}

struct buf *
geteblk(size_t size)
{
	struct buf *bp = getnewbuf(size);
	bp->b_flags = B_BUSY | B_INVAL;
	return bp;
}

/* Hand to the driver; completion arrives through biodone(). */
void
bstrategy(struct buf *bp)
{
	const struct bdevsw *bs = bdevsw_lookup(bp->b_dev);

	bp->b_flags &= ~(B_DONE | B_ERROR);
	bp->b_error = 0;
	bp->b_resid = bp->b_bcount;
	if (bs == NULL || bs->d_strategy == NULL) {
		bp->b_error = ENXIO;
		bp->b_flags |= B_ERROR;
		biodone(bp);
		return;
	}
	bs->d_strategy(bp);
}

int
biowait(struct buf *bp)
{
	spin_lock(&biolock);
	while (!(bp->b_flags & B_DONE)) {
		spin_unlock(&biolock);
		tsleep(bp, 0, "biowait", hz);
		spin_lock(&biolock);
	}
	spin_unlock(&biolock);
	return (bp->b_flags & B_ERROR) ? (bp->b_error ? bp->b_error : EIO) : 0;
}

void
biodone(struct buf *bp)
{
	spin_lock(&biolock);
	bp->b_flags |= B_DONE;
	spin_unlock(&biolock);
	if (bp->b_flags & B_ASYNC)
		brelse(bp);	/* async writes: nobody waits */
	else
		wakeup(bp);
}

int
bread(dev_t dev, daddr_t blkno, size_t size, struct buf **bpp)
{
	struct buf *bp = getblk(dev, blkno, size);
	int err = 0;

	if (!(bp->b_flags & B_DONE) || (bp->b_flags & B_ERROR)) {
		bp->b_flags |= B_READ;
		bp->b_flags &= ~B_ASYNC;
		bstrategy(bp);
		err = biowait(bp);
		bp->b_flags &= ~B_READ;
	}
	*bpp = bp;
	return err;
}

int
bwrite(struct buf *bp)
{
	int err;

	if (bp->b_flags & B_DELWRI) {
		bp->b_flags &= ~B_DELWRI;
		ndirty--;
	}
	bp->b_flags &= ~(B_READ | B_ASYNC);
	bstrategy(bp);
	err = biowait(bp);
	if (err)	/* delayed writes have no caller to tell: never silent */
		printf("bio: write error %d, dev %#x blk %lld size %ld\n",
		    err, (unsigned)bp->b_dev, (long long)bp->b_blkno,
		    (long)bp->b_bcount);
	brelse(bp);
	return err;
}

void
bawrite(struct buf *bp)
{
	/* kept synchronous for robustness; the syncer batches anyway */
	bwrite(bp);
}

void
bdwrite(struct buf *bp)
{
	if (!(bp->b_flags & B_DELWRI)) {
		bp->b_flags |= B_DELWRI;
		ndirty++;
	}
	bp->b_flags |= B_DONE;
	brelse(bp);
}

void
brelse(struct buf *bp)
{
	if (bp->b_flags & B_ERROR) {
		/* don't keep failed contents around */
		bp->b_flags |= B_INVAL;
		bp->b_flags &= ~B_DONE;
	}
	if (bp->b_flags & B_INVAL) {
		/* an invalidated buffer has nothing left to write */
		if (bp->b_flags & B_DELWRI) {
			bp->b_flags &= ~B_DELWRI;
			ndirty--;
		}
		bremhash(bp);
		LIST_INSERT_HEAD(&bufinval, bp, b_hash);
		bp->b_dev = NODEV;
		TAILQ_INSERT_HEAD(&freelist, bp, b_lru);
	} else
		TAILQ_INSERT_TAIL(&freelist, bp, b_lru);
	if (bp->b_flags & B_WANTED)
		wakeup(bp);
	bp->b_flags &= ~(B_BUSY | B_WANTED | B_ASYNC);
}

/*
 * Write the dirty buffers of dev (NODEV: all).  They are taken off the
 * free list a batch at a time in one pass, then written: restarting the
 * walk from the head after every write (bwrite sleeps and the list
 * changes) cost a pass over every clean buffer per dirty one.
 */
#define BFLUSH_BATCH	64

void
bflush(dev_t dev)
{
	struct buf *batch[BFLUSH_BATCH], *bp, *nbp;
	int n;

	do {
		n = 0;
		for (bp = TAILQ_FIRST(&freelist); bp != NULL && n < BFLUSH_BATCH;
		    bp = nbp) {
			nbp = TAILQ_NEXT(bp, b_lru);
			if ((bp->b_flags & B_DELWRI) &&
			    (dev == NODEV || bp->b_dev == dev)) {
				TAILQ_REMOVE(&freelist, bp, b_lru);
				bp->b_flags |= B_BUSY;
				batch[n++] = bp;
			}
		}
		for (int i = 0; i < n; i++)
			bwrite(batch[i]);
	} while (n == BFLUSH_BATCH);
}

void
binval(dev_t dev)
{
	struct buf *bp;

	TAILQ_FOREACH(bp, &freelist, b_lru)
		if (bp->b_dev == dev && !(bp->b_flags & B_DELWRI))
			bp->b_flags |= B_INVAL;
}

/*
 * Forget cached data for a freed extent, dirty or not, so a stale
 * write-back can never land on a block that has been reallocated.
 */
void
bdiscard(dev_t dev, daddr_t blkno, size_t size)
{
	daddr_t end = blkno + (daddr_t)(size / DEV_BSIZE);
	struct buf key, *bp;

	/* a buffer is at most MAXBSIZE: none starting earlier can overlap */
	key.b_dev = dev;
	key.b_blkno = blkno - btodb(MAXBSIZE);
	bp = RB_NFIND(buftree, &bufrb, &key);
	for (; bp != NULL && bp->b_dev == dev && bp->b_blkno < end;
	    bp = RB_NEXT(buftree, &bufrb, bp)) {
		if (bp->b_flags & (B_INVAL | B_BUSY))
			continue;
		daddr_t bend = bp->b_blkno + (daddr_t)(bp->b_bcount / DEV_BSIZE);
		if (bend > blkno) {
			if (bp->b_flags & B_DELWRI) {
				bp->b_flags &= ~B_DELWRI;
				ndirty--;
			}
			bp->b_flags |= B_INVAL;
		}
	}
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
	KERNEL_LOCK();
	for (;;) {
		static int chan;
		tsleep(&chan, 0, "syncer", 5 * hz);
		if (ndirty)
			bufsync();
	}
}

void
syncer_start(void)
{
	kthread_create(syncer, NULL, "syncer");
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
	for (bp = TAILQ_FIRST(&freelist); bp != NULL; bp = nbp) {
		nbp = TAILQ_NEXT(bp, b_lru);
		if (bp->b_flags & (B_BUSY | B_DELWRI))
			continue;
		TAILQ_REMOVE(&freelist, bp, b_lru);
		bremhash(bp);
		bufbytes -= bp->b_bufsize;
		nbufs--;
		free(bp->b_data, M_DEVBUF, bp->b_bufsize);
		free(bp, M_DEVBUF, sizeof(*bp));
		n++;
	}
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
