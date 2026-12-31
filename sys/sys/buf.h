/*
 * Buffer cache.  A buffer caches one (device, block) extent of any
 * size; blocks are in DEV_BSIZE (512-byte) units as in BSD.
 */
#ifndef _SYS_BUF_H_
#define _SYS_BUF_H_
#include <sys/param.h>
#include <sys/queue.h>
#include <sys/tree.h>

#define DEV_BSHIFT	9
#define DEV_BSIZE	(1 << DEV_BSHIFT)
#define MAXBSIZE	(64 * 1024)
#define btodb(b)	((b) >> DEV_BSHIFT)
#define dbtob(d)	((d) << DEV_BSHIFT)

struct buf {
	LIST_ENTRY(buf)	 b_hash;
	TAILQ_ENTRY(buf) b_lru;		/* on the free list when !B_BUSY */
	dev_t		 b_dev;
	daddr_t		 b_blkno;	/* DEV_BSIZE units */
	size_t		 b_bcount;	/* valid bytes */
	size_t		 b_bufsize;	/* allocated bytes */
	void		*b_data;
	volatile int	 b_flags;
	int		 b_error;
	size_t		 b_resid;
	void		*b_private;	/* driver use */
	daddr_t		 b_rawblkno;	/* absolute sector, set by the disk layer */
	RB_ENTRY(buf)	 b_rbnode;	/* hashed buffers, by (dev, blkno) */
	int		 b_inrb;
	int		 b_mapped;	/* data pages may be in page tables */
	RB_ENTRY(buf)	 b_dnode;	/* B_DELWRI buffers, same order */
	size_t		 b_doff, b_dend; /* B_DELWRI: what was changed */
	size_t		 b_jlen;	/* B_JOURNAL: counted in bj_bytes() */
};

/* neighbouring blocks moved by one disk command, in bytes and buffers */
#define MAXRUN		(256 * 1024)
#define MAXRUNBUFS	64

#define B_BUSY		0x0001
#define B_DONE		0x0002
#define B_READ		0x0004
#define B_WRITE		0x0000
#define B_DELWRI	0x0008		/* dirty, write later */
#define B_INVAL		0x0010
#define B_ERROR		0x0020
#define B_WANTED	0x0040
#define B_ASYNC		0x0080
#define B_RAW		0x0100		/* uncached transfer (physio) */
#define B_LAZY		0x0200		/* B_DELWRI, but fsync can do without */
#define B_JOURNAL	0x0400		/* changed: not home before the journal */

/*
 * b_flags changes from several places at once (the owner of a busy
 * buffer, a thread marking it B_WANTED, biodone at interrupt time):
 * every read-modify-write is atomic.
 */
#define BUF_SET(bp, f)	__atomic_or_fetch(&(bp)->b_flags, (f), __ATOMIC_RELEASE)
#define BUF_CLR(bp, f)	__atomic_and_fetch(&(bp)->b_flags, ~(f), __ATOMIC_RELEASE)

/*
 * The part of a buffer a driver has to write: of a delayed write only what
 * was changed, in whole 4 KiB pages (what flash writes at its best).
 */
static inline void
buf_dirty(const struct buf *bp, size_t *off, size_t *len)
{
	size_t o = 0, e = bp->b_bcount;

	if ((bp->b_flags & (B_DELWRI | B_READ)) == B_DELWRI &&
	    bp->b_doff < bp->b_dend) {
		o = bp->b_doff & ~(size_t)4095;
		e = (bp->b_dend + 4095) & ~(size_t)4095;
		if (e > bp->b_bcount)
			e = bp->b_bcount;
		if (o >= e)
			o = 0;
	}
	*off = o;
	*len = e - o;
}

void		 bufinit(void);
struct buf	*getblk(dev_t, daddr_t, size_t);
struct buf	*geteblk(size_t);
int		 bread(dev_t, daddr_t, size_t, struct buf **);
int		 bread_more(struct buf *, int);
void		 bread_ahead(dev_t, daddr_t, size_t, int);
int		 bstrategy_async(struct buf **, int);
int		 bwrite(struct buf *);
void		 bdwrite(struct buf *);
void		 bdwrite_part(struct buf *, size_t off, size_t len);
void		 bdwrite_lazy(struct buf *);
void		 bgrow(struct buf *, size_t);
void		 bawrite(struct buf *);
void		 brelse(struct buf *);
int		 biowait(struct buf *);
void		 biodone(struct buf *);
int		 bflush(dev_t);		/* dirty buffers of dev to stable storage */
int		 bflush_fsync(dev_t);	/* the same without the B_LAZY ones */
void		 binval(dev_t);		/* forget all buffers of dev */
void		 bdiscard(dev_t, daddr_t, size_t); /* freed extent */
void		 bufsync(void);
paddr_t		 buf_page(struct buf *, size_t off); /* + a reference */
void		 bstrategy(struct buf *);
void		 bstrategy_run(struct buf **, int);
size_t		 buf_stats(char *, size_t);
int		 buf_drain(void);
size_t		 buf_shrink(size_t);	/* pagedaemon: free clean buffers */

/*
 * For a journaled file system (ffs_journal.c).  A buffer given back with
 * bdwrite_journal() stays in the cache, unwritten, until the journal has it.
 */
void		 bdwrite_journal(struct buf *);
int		 bj_collect(dev_t, struct buf **, int max);
void		 bj_done(struct buf *);	/* journaled: an ordinary delayed write */
size_t		 bj_bytes(dev_t);
int		 bwrite_through(struct buf **, int);	/* write and forget */
#endif
