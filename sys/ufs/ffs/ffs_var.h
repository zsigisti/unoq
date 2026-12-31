/*
 * Native FFS2 implementation: in-core structures.  The on-disk format
 * is OpenBSD's (ufs/ffs/fs.h, ufs/ufs/dinode.h, ufs/ufs/dir.h), so
 * newfs, fsck_ffs, dumpfs and dump interoperate.  No soft updates, no
 * UFS1: buffered metadata, synced by the syncer and on unmount.
 */
#ifndef _UFS_FFS_VAR_H_
#define _UFS_FFS_VAR_H_
#include <sys/param.h>
#include <sys/queue.h>
#include <sys/buf.h>
#include <sys/hash.h>
#include <ufs/ffs/fs.h>
#include <ufs/ufs/dinode.h>
#include <ufs/ufs/dir.h>

struct vnode;
struct mount;
struct fs_trim;

struct ffsmount {
	struct mount	*um_mount;
	dev_t		 um_dev;	/* block device */
	struct fs	*um_fs;		/* in-core superblock (fs_sbsize) */
	int		 um_ronly;
	TAILQ_HEAD(, inode) um_inodes;	/* all in-core inodes; unused ones
					   in the order they went unused */
	u_int		 um_ninodes;	/* length of um_inodes */
	uint8_t		*um_trimmed;	/* per group: the disk knows what is
					   free in it (NULL: none does) */
	LIST_HEAD(inohash, inode) *um_ihash;	/* by i_number */
	u_int		 um_ihashmask;
	struct ffsjournal *um_j;	/* NULL: no journal */
};
#define FFS_IHASHHEAD(ump, ino) \
	(&(ump)->um_ihash[khash2(0, (ino)) & (ump)->um_ihashmask])

struct inode {
	TAILQ_ENTRY(inode) i_list;
	LIST_ENTRY(inode) i_hash;
	struct ffsmount	*i_ump;
	struct fs	*i_fs;
	ino_t		 i_number;
	struct ufs2_dinode i_din;
	struct vnode	*i_vnode;
	int		 i_flag;
	int		 i_ranext, i_rarun;	/* read-ahead hints, unlocked */
	uint32_t	 i_ncver;	/* bumped on every entry change (name cache) */
	int		 i_recent;	/* looked up since the cache was trimmed */
#define IN_MODIFIED	0x1		/* dinode needs writing */
};

#define VTOI(vp)	((struct inode *)(vp)->v_data)
#define DIP(ip)		(&(ip)->i_din)

/* ffs_alloc.c */
int	ffs_alloc(struct inode *, daddr_t lbn, daddr_t pref, int size,
	    daddr_t *bnp);
int	ffs_realloccg(struct inode *, daddr_t lbn, daddr_t bprev, int osize,
	    int nsize, daddr_t *bnp);
void	ffs_blkfree(struct ffsmount *, daddr_t bno, long size);
int	ffs_trimgroup(struct ffsmount *, struct fs_trim *);
int	ffs_ialloc(struct inode *pip, mode_t mode, ino_t *inop);
void	ffs_ifree(struct ffsmount *, ino_t ino, mode_t mode);
void	ffs_cg_flush(struct ffsmount *);

/* ffs_inode.c */
int	ffs_iget(struct ffsmount *, ino_t, struct vnode **);
int	ffs_iupdate(struct inode *);
int	ffs_bmap(struct inode *, daddr_t lbn, daddr_t *bnp);
int	ffs_getpages(struct vnode *, off_t, int, paddr_t *);
int	ffs_vbmap(struct vnode *, off_t, dev_t *, daddr_t *, size_t *);
int	ffs_balloc(struct inode *, off_t off, int size, int clear);
int	ffs_truncate(struct inode *, off_t length);
int	ffs_reap_unlinked(struct ffsmount *);
u_int	ffs_icache_max(void);
int	ffs_rdwr(struct inode *, struct uio *, int ioflag);
void	ffs_itimes(struct inode *, int acc, int mod, int chg);
extern const struct vops ffs_vops;

/* ffs_vfsops.c */
void	ffs_flush_inodes(struct ffsmount *);
uint64_t ffs_sbupdate(struct ffsmount *, int journal);
uint64_t ffs_sbsum(struct ffsmount *);

/* ffs_journal.c */
void	ffs_commit(struct ffsmount *);
void	ffs_journal_start(struct ffsmount *);
void	ffs_journal_stop(struct ffsmount *);
int	ffs_journal_free(struct ffsmount *, daddr_t bno, long size);
uint64_t ffs_journal_pending(struct ffsmount *);
uint32_t ffs_journal_replay(dev_t, const char *, uint64_t **);

/* a changed block of metadata */
static inline void
ffs_mdwrite(struct ffsmount *ump, struct buf *bp)
{
	if (ump->um_j != NULL)
		bdwrite_journal(bp);
	else
		bdwrite(bp);
}

/* a block of ip's contents: metadata unless ip is an ordinary file */
static inline void
ffs_dwrite(struct inode *ip, struct buf *bp)
{
	if ((ip->i_din.di_mode & 0170000) != 0100000)	/* not S_IFREG */
		ffs_mdwrite(ip->i_ump, bp);
	else
		bdwrite(bp);
}

/* ... of which only len bytes at off changed */
static inline void
ffs_mdwrite_part(struct ffsmount *ump, struct buf *bp, size_t off, size_t len)
{
	if (ump->um_j != NULL)
		bdwrite_journal(bp);
	else
		bdwrite_part(bp, off, len);
}
#endif
