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

void
bflush(dev_t dev)
{
	struct buf *bp;
	int again;

	do {
		again = 0;
		TAILQ_FOREACH(bp, &freelist, b_lru) {
			if ((bp->b_flags & B_DELWRI) &&
			    (dev == NODEV || bp->b_dev == dev)) {
				TAILQ_REMOVE(&freelist, bp, b_lru);
				bp->b_flags |= B_BUSY;
				bwrite(bp);
				again = 1;
				break;	/* list changed */
			}
		}
	} while (again);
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
	struct buf *bp;

	TAILQ_FOREACH(bp, &freelist, b_lru) {
		if (bp->b_dev != dev || (bp->b_flags & B_INVAL))
			continue;
		daddr_t bend = bp->b_blkno + (daddr_t)(bp->b_bcount / DEV_BSIZE);
		if (bp->b_blkno < end && bend > blkno) {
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
