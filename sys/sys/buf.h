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
};

/* neighbouring blocks moved by one disk command, in bytes and buffers */
#define MAXRUN		(256 * 1024)
#define MAXRUNBUFS	32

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

/*
 * b_flags changes from several places at once (the owner of a busy
 * buffer, a thread marking it B_WANTED, biodone at interrupt time):
 * every read-modify-write is atomic.
 */
#define BUF_SET(bp, f)	__atomic_or_fetch(&(bp)->b_flags, (f), __ATOMIC_RELEASE)
#define BUF_CLR(bp, f)	__atomic_and_fetch(&(bp)->b_flags, ~(f), __ATOMIC_RELEASE)

void		 bufinit(void);
struct buf	*getblk(dev_t, daddr_t, size_t);
struct buf	*geteblk(size_t);
int		 bread(dev_t, daddr_t, size_t, struct buf **);
int		 bread_more(struct buf *, int);
int		 bwrite(struct buf *);
void		 bdwrite(struct buf *);
void		 bgrow(struct buf *, size_t);
void		 bawrite(struct buf *);
void		 brelse(struct buf *);
int		 biowait(struct buf *);
void		 biodone(struct buf *);
int		 bflush(dev_t);		/* dirty buffers of dev to stable storage */
void		 binval(dev_t);		/* forget all buffers of dev */
void		 bdiscard(dev_t, daddr_t, size_t); /* freed extent */
void		 bufsync(void);
paddr_t		 buf_page(struct buf *, size_t off); /* + a reference */
void		 bstrategy(struct buf *);
void		 bstrategy_run(struct buf **, int);
size_t		 buf_stats(char *, size_t);
int		 buf_drain(void);
size_t		 buf_shrink(size_t);	/* pagedaemon: free clean buffers */
#endif
