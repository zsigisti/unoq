/*
 * FFS2 inodes: cache, block map, allocation, truncation, file I/O.
 *
 * FFS layout rule kept here: every block of a file is a full block,
 * except that a small file (all blocks direct) may end in a fragment
 * run sized fragroundup(size % bsize).  Growing such a file first
 * turns its tail into a full block.
 */
#include <sys/systm.h>
#include <sys/malloc.h>
#include <sys/proc.h>
#include <sys/buf.h>
#include <sys/vnode.h>
#include <sys/uio.h>
#include <sys/stat.h>
#include <machine/cpu.h>
#include <ufs/ffs/ffs_var.h>

extern const struct vops ffs_specops_tmpl, ffs_vops;
extern struct vops ffs_specops;

/* size of logical block lbn given the current file size */
static long
blksz(struct inode *ip, daddr_t lbn, uint64_t size)
{
	struct fs *fs = ip->i_fs;

	if (lbn >= NDADDR || size >= (uint64_t)(lbn + 1) << fs->fs_bshift)
		return fs->fs_bsize;
	return fragroundup(fs, blkoff(fs, size));
}

static enum vtype
mode2vtype(mode_t m)
{
	switch (m & S_IFMT) {
	case S_IFDIR: return VDIR;
	case S_IFREG: return VREG;
	case S_IFLNK: return VLNK;
	case S_IFCHR: return VCHR;
	case S_IFBLK: return VBLK;
	case S_IFIFO: return VFIFO;
	case S_IFSOCK: return VSOCK;
	}
	return VNON;
}

int
ffs_iget(struct ffsmount *ump, ino_t ino, struct vnode **vpp)
{
	struct fs *fs = ump->um_fs;
	struct inode *ip;
	struct buf *bp;
	int err;

	struct inode *xp;

	struct mutex *m = &ump->um_mount->mnt_vmtx;

	if (ino < ROOTINO || ino >= (ino_t)fs->fs_ipg * fs->fs_ncg)
		return EINVAL;
	/*
	 * Mostly the first of the chain is it, and not in the CPU's cache:
	 * fetch it before others have to wait for the lock.  It may be freed
	 * by now, but its memory can still be read, and a prefetch of
	 * whatever is there does no harm.
	 */
	ip = __atomic_load_n(&LIST_FIRST(FFS_IHASHHEAD(ump, ino)),
	    __ATOMIC_RELAXED);
	if (ip != NULL)
		__builtin_prefetch(__atomic_load_n(&ip->i_vnode,
		    __ATOMIC_RELAXED), 1);
	/* under mnt_vmtx: a vnode found unused can't be freed meanwhile */
	mtx_enter(m);
	LIST_FOREACH(ip, FFS_IHASHHEAD(ump, ino), i_hash)
		if (ip->i_number == ino) {
			vref(ip->i_vnode);
			if (!ip->i_recent)
				ip->i_recent = 1;
			mtx_leave(m);
			*vpp = ip->i_vnode;
			return 0;
		}
	mtx_leave(m);
	/*
	 * malloc, bread and vnalloc can sleep, and lookups run in parallel
	 * (the mount lock is shared): by the time we have the inode another
	 * thread may have loaded the same one.  Two in-core copies of one
	 * inode corrupt the file system, so look again after the last sleep
	 * and keep the copy that got there first.
	 */
	ip = malloc(sizeof(*ip), M_DEVBUF, M_WAITOK | M_ZERO);
	if ((err = bread(ump->um_dev, fsbtodb(fs, ino_to_fsba(fs, ino)),
	    fs->fs_bsize, &bp)) != 0) {
		brelse(bp);
		free(ip, M_DEVBUF, sizeof(*ip));
		return err;
	}
	ip->i_ump = ump;
	ip->i_fs = fs;
	ip->i_number = ino;
	ip->i_din = ((struct ufs2_dinode *)bp->b_data)[ino_to_fsbo(fs, ino)];
	brelse(bp);
	enum vtype t = mode2vtype(ip->i_din.di_mode);
	ip->i_vnode = vnalloc(t, (t == VCHR || t == VBLK) ? &ffs_specops :
	    &ffs_vops, ip, ump->um_mount);
	if (t == VCHR || t == VBLK)
		ip->i_vnode->v_rdev = (dev_t)ip->i_din.di_db[0];
	mtx_enter(m);
	LIST_FOREACH(xp, FFS_IHASHHEAD(ump, ino), i_hash)
		if (xp->i_number == ino) {
			vref(xp->i_vnode);
			mtx_leave(m);
			free(ip->i_vnode, M_DEVBUF, sizeof(struct vnode));
			free(ip, M_DEVBUF, sizeof(*ip));
			*vpp = xp->i_vnode;
			return 0;
		}
	TAILQ_INSERT_TAIL(&ump->um_inodes, ip, i_list);
	ump->um_ninodes++;
	LIST_INSERT_HEAD(FFS_IHASHHEAD(ump, ino), ip, i_hash);
	mtx_leave(m);
	*vpp = ip->i_vnode;
	return 0;
}

int
ffs_iupdate(struct inode *ip)
{
	struct fs *fs = ip->i_fs;
	struct buf *bp;
	int err;

	if (!(ip->i_flag & IN_MODIFIED) || ip->i_ump->um_ronly)
		return 0;
	if ((err = bread(ip->i_ump->um_dev, fsbtodb(fs, ino_to_fsba(fs,
	    ip->i_number)), fs->fs_bsize, &bp)) != 0) {
		brelse(bp);
		return err;
	}
	((struct ufs2_dinode *)bp->b_data)[ino_to_fsbo(fs, ip->i_number)] =
	    ip->i_din;
	ip->i_flag &= ~IN_MODIFIED;
	ffs_mdwrite_part(ip->i_ump, bp, ino_to_fsbo(fs, ip->i_number) *
	    sizeof(struct ufs2_dinode), sizeof(struct ufs2_dinode));
	return 0;
}

void
ffs_itimes(struct inode *ip, int acc, int mod, int chg)
{
	struct timespec ts;

	vfs_timestamp(&ts);
	if (acc) {
		DIP(ip)->di_atime = ts.tv_sec;
		DIP(ip)->di_atimensec = ts.tv_nsec;
	}
	if (mod) {
		DIP(ip)->di_mtime = ts.tv_sec;
		DIP(ip)->di_mtimensec = ts.tv_nsec;
	}
	if (chg || mod) {
		DIP(ip)->di_ctime = ts.tv_sec;
		DIP(ip)->di_ctimensec = ts.tv_nsec;
	}
	ip->i_flag |= IN_MODIFIED;
}

/* ---- block map ---- */

/*
 * Locate lbn: level -1 = direct (*slot = &di_db[lbn]); otherwise the
 * chain of indirect levels with an index at each.
 */
static int
lbn_path(struct fs *fs, daddr_t lbn, int *levels, long idx[3])
{
	daddr_t n = NINDIR(fs);

	if (lbn < NDADDR)
		return 0;
	lbn -= NDADDR;
	if (lbn < n) {
		*levels = 1;
		idx[0] = lbn;
		return 1;
	}
	lbn -= n;
	if (lbn < n * n) {
		*levels = 2;
		idx[0] = lbn / n;
		idx[1] = lbn % n;
		return 2;
	}
	lbn -= n * n;
	*levels = 3;
	idx[0] = lbn / (n * n);
	idx[1] = (lbn / n) % n;
	idx[2] = lbn % n;
	return 3;
}

/* How many of the n block pointers at ent lie one after the other. */
static int
adjacent(struct fs *fs, const int64_t *ent, int n)
{
	int i = 1;

	while (i < n && ent[i] == ent[0] + i * fs->fs_frag)
		i++;
	return i;
}

/*
 * Map (and with alloc, create) the block for lbn; data blocks created
 * here are full blocks (indirect range) and are zeroed.  With runp: how
 * many blocks from lbn on, at most *runp, are adjacent on the disk.
 */
static int
bmap_ind(struct inode *ip, daddr_t lbn, int alloc, daddr_t *bnp, int *runp)
{
	struct fs *fs = ip->i_fs;
	struct ffsmount *ump = ip->i_ump;
	int levels, err;
	long idx[3];
	daddr_t bn;

	lbn_path(fs, lbn, &levels, idx);
	bn = DIP(ip)->di_ib[levels - 1];
	if (bn == 0) {
		if (!alloc) {
			*bnp = 0;
			return 0;
		}
		if ((err = ffs_alloc(ip, lbn, 0, fs->fs_bsize, &bn)) != 0)
			return err;
		struct buf *nbp = getblk(ump->um_dev, fsbtodb(fs, bn),
		    fs->fs_bsize);
		memset(nbp->b_data, 0, fs->fs_bsize);
		BUF_SET(nbp, B_DONE);
		ffs_mdwrite(ump, nbp);
		DIP(ip)->di_ib[levels - 1] = bn;
		ip->i_flag |= IN_MODIFIED;
	}
	for (int l = 0; l < levels; l++) {
		struct buf *bp;
		if ((err = bread(ump->um_dev, fsbtodb(fs, bn), fs->fs_bsize,
		    &bp)) != 0) {
			brelse(bp);
			return err;
		}
		int64_t *ent = (int64_t *)bp->b_data;
		daddr_t nb = ent[idx[l]];
		if (nb == 0 && alloc) {
			if ((err = ffs_alloc(ip, lbn, bn, fs->fs_bsize, &nb))) {
				brelse(bp);
				return err;
			}
			struct buf *nbp = getblk(ump->um_dev, fsbtodb(fs, nb),
			    fs->fs_bsize);
			memset(nbp->b_data, 0, fs->fs_bsize);
			BUF_SET(nbp, B_DONE);
			if (l == levels - 1)	/* the file's own block */
				ffs_dwrite(ip, nbp);
			else
				ffs_mdwrite(ump, nbp);
			ent[idx[l]] = nb;
			ffs_mdwrite_part(ump, bp, idx[l] * sizeof(ent[0]),
			    sizeof(ent[0]));
		} else {
			if (runp != NULL && nb != 0 && l == levels - 1)
				*runp = adjacent(fs, &ent[idx[l]],
				    (int)MIN((long)*runp, NINDIR(fs) - idx[l]));
			brelse(bp);
		}
		if (nb == 0) {
			*bnp = 0;
			return 0;
		}
		bn = nb;
	}
	*bnp = bn;
	return 0;
}

static int
ffs_bmap_run(struct inode *ip, daddr_t lbn, daddr_t *bnp, int *runp)
{
	if (lbn < NDADDR) {
		*bnp = DIP(ip)->di_db[lbn];
		if (runp != NULL && *bnp != 0)
			*runp = adjacent(ip->i_fs, &DIP(ip)->di_db[lbn],
			    (int)MIN((daddr_t)*runp, NDADDR - lbn));
		return 0;
	}
	return bmap_ind(ip, lbn, 0, bnp, runp);
}

int
ffs_bmap(struct inode *ip, daddr_t lbn, daddr_t *bnp)
{
	return ffs_bmap_run(ip, lbn, bnp, NULL);
}

static int
zero_new(struct inode *ip, daddr_t bn, long size)
{
	struct buf *bp = getblk(ip->i_ump->um_dev, fsbtodb(ip->i_fs, bn), size);

	memset(bp->b_data, 0, size);
	BUF_SET(bp, B_DONE);
	ffs_dwrite(ip, bp);
	return 0;
}

/*
 * Make sure the block holding [off, off+size) exists at the right size
 * for a file that will be max(old size, off+size) long.  Does not
 * change di_size.
 */
int
ffs_balloc(struct inode *ip, off_t off, int size, int clear)
{
	struct fs *fs = ip->i_fs;
	uint64_t osz = DIP(ip)->di_size;
	uint64_t nsz = MAX(osz, (uint64_t)off + size);
	daddr_t lbn = lblkno(fs, off), lastlbn = lblkno(fs, osz), bn;
	int err;

	/* a fragment tail that is no longer last becomes a full block */
	if (lastlbn < NDADDR && lastlbn < lbn && blkoff(fs, osz) != 0 &&
	    DIP(ip)->di_db[lastlbn] != 0) {
		long os = blksz(ip, lastlbn, osz);
		if (os < fs->fs_bsize) {
			if ((err = ffs_realloccg(ip, lastlbn,
			    DIP(ip)->di_db[lastlbn], os, fs->fs_bsize, &bn)))
				return err;
			DIP(ip)->di_db[lastlbn] = bn;
			ip->i_flag |= IN_MODIFIED;
		}
	}
	if (lbn >= NDADDR) {
		daddr_t was;
		if ((err = bmap_ind(ip, lbn, 0, &was, NULL)) != 0)
			return err;
		if (was)
			return 0;
		return bmap_ind(ip, lbn, 1, &bn, NULL);
	}
	long want = blksz(ip, lbn, nsz);
	bn = DIP(ip)->di_db[lbn];
	if (bn == 0) {
		if ((err = ffs_alloc(ip, lbn, lbn > 0 ? DIP(ip)->di_db[lbn - 1] :
		    0, want, &bn)) != 0)
			return err;
		DIP(ip)->di_db[lbn] = bn;
		ip->i_flag |= IN_MODIFIED;
		return zero_new(ip, bn, want);
	}
	long have = blksz(ip, lbn, osz);
	if (have < want) {
		if ((err = ffs_realloccg(ip, lbn, bn, have, want, &bn)) != 0)
			return err;
		DIP(ip)->di_db[lbn] = bn;
		ip->i_flag |= IN_MODIFIED;
	}
	return 0;
}

/* ---- truncation ---- */

/*
 * Free the part of the indirect tree rooted at bn (level 0 = entries
 * are data blocks) that lies beyond lastkeep (absolute lbn).  base is
 * the first lbn this block covers.  Returns 1 if bn became empty.
 */
static int
free_ind(struct inode *ip, daddr_t bn, int level, daddr_t base,
    daddr_t lastkeep)
{
	struct fs *fs = ip->i_fs;
	struct buf *bp;
	daddr_t per = 1;
	int empty = 1, dirty = 0;

	for (int i = 0; i < level; i++)
		per *= NINDIR(fs);
	if (bread(ip->i_ump->um_dev, fsbtodb(fs, bn), fs->fs_bsize, &bp)) {
		brelse(bp);
		return 0;
	}
	int64_t *ent = (int64_t *)bp->b_data;
	for (long i = 0; i < NINDIR(fs); i++) {
		daddr_t first = base + i * per;
		if (ent[i] == 0)
			continue;
		if (first + per - 1 <= lastkeep) {
			empty = 0;
			continue;
		}
		int gone = 1;
		if (level > 0)
			gone = free_ind(ip, ent[i], level - 1, first, lastkeep);
		if (gone) {
			ffs_blkfree(ip->i_ump, ent[i], fs->fs_bsize);
			DIP(ip)->di_blocks -= btodb(fs->fs_bsize);
			ent[i] = 0;
			dirty = 1;
		} else
			empty = 0;
	}
	if (dirty && !empty)
		ffs_mdwrite(ip->i_ump, bp);
	else
		brelse(bp);
	return empty;
}

int
ffs_truncate(struct inode *ip, off_t length)
{
	struct fs *fs = ip->i_fs;
	uint64_t osz = DIP(ip)->di_size;
	int err;

	if (ip->i_ump->um_ronly)
		return EROFS;
	if (S_ISLNK(DIP(ip)->di_mode) && osz < (uint64_t)fs->fs_maxsymlinklen &&
	    DIP(ip)->di_blocks == 0) {
		/* short symlink kept in the inode */
		memset(DIP(ip)->di_db, 0, sizeof(DIP(ip)->di_db) +
		    sizeof(DIP(ip)->di_ib));
		DIP(ip)->di_size = length;
		ip->i_flag |= IN_MODIFIED;
		return 0;
	}
	if ((uint64_t)length >= osz) {
		if ((uint64_t)length > osz) {
			/* grow: allocate the last byte's block (keeps the
			 * fragment rule simple), the rest stays sparse */
			if ((err = ffs_balloc(ip, length - 1, 1, 1)) != 0)
				return err;
			DIP(ip)->di_size = length;
		}
		ffs_itimes(ip, 0, 1, 1);
		return 0;
	}
	daddr_t lastkeep = length > 0 ? lblkno(fs, length - 1) : -1;

	/* direct blocks */
	for (daddr_t lbn = NDADDR - 1; lbn >= 0; lbn--) {
		daddr_t bn = DIP(ip)->di_db[lbn];
		if (bn == 0)
			continue;
		long os = blksz(ip, lbn, osz);
		if (lbn > lastkeep) {
			ffs_blkfree(ip->i_ump, bn, os);
			DIP(ip)->di_blocks -= btodb(os);
			DIP(ip)->di_db[lbn] = 0;
		} else if (lbn == lastkeep) {
			long ns = blksz(ip, lbn, length);
			if (ns < os) {
				/*
				 * The cached copy ends where the block now
				 * does.  Left at its old size it overlaps
				 * the freed fragments, and discarding those
				 * threw it away with the kept data in it,
				 * if that was not on the disk yet.
				 */
				struct buf *bp;
				err = bread(ip->i_ump->um_dev, fsbtodb(fs, bn),
				    os, &bp);
				if (err) {
					brelse(bp);
					return err;
				}
				bp->b_bcount = ns;
				if (bp->b_flags & B_DELWRI)
					bdwrite(bp);
				else
					brelse(bp);
				ffs_blkfree(ip->i_ump, bn + numfrags(fs, ns),
				    os - ns);
				DIP(ip)->di_blocks -= btodb(os - ns);
			}
		}
	}
	/* indirect trees */
	daddr_t base = NDADDR, per = NINDIR(fs);
	for (int l = 0; l < NIADDR; l++) {
		daddr_t bn = DIP(ip)->di_ib[l];
		if (bn != 0 && free_ind(ip, bn, l, base, lastkeep)) {
			ffs_blkfree(ip->i_ump, bn, fs->fs_bsize);
			DIP(ip)->di_blocks -= btodb(fs->fs_bsize);
			DIP(ip)->di_ib[l] = 0;
		}
		base += per;
		per *= NINDIR(fs);
	}
	/* zero the tail of a partial last block */
	if (length > 0 && blkoff(fs, length) != 0) {
		daddr_t bn;
		if (ffs_bmap(ip, lastkeep, &bn) == 0 && bn != 0) {
			struct buf *bp;
			long bs = blksz(ip, lastkeep, length);
			if (bread(ip->i_ump->um_dev, fsbtodb(fs, bn), bs, &bp) == 0) {
				memset((char *)bp->b_data + blkoff(fs, length), 0,
				    bs - blkoff(fs, length));
				ffs_dwrite(ip, bp);
			} else
				brelse(bp);
		}
	}
	DIP(ip)->di_size = length;
	ffs_itimes(ip, 0, 1, 1);
	return 0;
}

/* ---- file I/O ---- */

/*
 * How many blocks behind lbn to read along with it, of the `adj' that
 * follow it on the disk: as many as this request goes on for, or if the
 * file is being read in order twice as many as last time, up to MAXRUN.
 */
static int
ffs_readahead(struct inode *ip, daddr_t lbn, int adj, size_t want)
{
	struct fs *fs = ip->i_fs;
	int max = MAXRUN >> fs->fs_bshift, run = 1, n;

	if (lbn == __atomic_load_n(&ip->i_ranext, __ATOMIC_RELAXED))
		run = MIN(max, MAX(4, 2 * __atomic_load_n(&ip->i_rarun,
		    __ATOMIC_RELAXED)));
	__atomic_store_n(&ip->i_rarun, run, __ATOMIC_RELAXED);
	n = MIN(adj, MAX(run, (int)MIN(howmany(want, (size_t)fs->fs_bsize),
	    (size_t)max)) - 1);
	__atomic_store_n(&ip->i_ranext, (int)(lbn + n + 1), __ATOMIC_RELAXED);
	return n;
}

/*
 * The reader is at lbn.  If it goes through the file in order and is half
 * way through what was read last, start on the next piece now, so the disk
 * is busy while this one is being used.
 */
static void
ffs_readnext(struct inode *ip, daddr_t lbn, daddr_t last)
{
	struct fs *fs = ip->i_fs;
	daddr_t next = __atomic_load_n(&ip->i_ranext, __ATOMIC_RELAXED), bn;
	int run = __atomic_load_n(&ip->i_rarun, __ATOMIC_RELAXED), adj;

	if (run < 4 || lbn >= next || next - lbn > (run + 1) / 2 ||
	    next >= last)
		return;
	adj = run = MIN(2 * run, MAXRUN >> fs->fs_bshift);
	if (ffs_bmap_run(ip, next, &bn, &adj) != 0 || bn == 0)
		return;
	adj = MIN(adj, (int)MIN(last - next, (daddr_t)run));
	/* two readers of one file: one of them does it */
	int was = (int)next;
	if (!__atomic_compare_exchange_n(&ip->i_ranext, &was, (int)next + adj,
	    0, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
		return;
	__atomic_store_n(&ip->i_rarun, run, __ATOMIC_RELAXED);
	bread_ahead(ip->i_ump->um_dev, fsbtodb(fs, bn), fs->fs_bsize, adj);
}

int
ffs_rdwr(struct inode *ip, struct uio *uio, int ioflag)
{
	struct fs *fs = ip->i_fs;
	dev_t dev = ip->i_ump->um_dev;
	int err = 0;

	if (uio->uio_offset < 0)
		return EINVAL;
	if (uio->uio_rw == UIO_READ) {
		/*
		 * The last mapping looked up: mlbn is at mbn, and mrun
		 * blocks from there on are adjacent.  Good for this call,
		 * which holds the mount lock.
		 */
		daddr_t mlbn = 0, mbn = 0, last = lblkno(fs, DIP(ip)->di_size);
		int mrun = 0, max = MAXRUN >> fs->fs_bshift;

		while (uio->uio_resid > 0 &&
		    (uint64_t)uio->uio_offset < DIP(ip)->di_size) {
			daddr_t lbn = lblkno(fs, uio->uio_offset), bn;
			long off = blkoff(fs, uio->uio_offset);
			long bs = blksz(ip, lbn, DIP(ip)->di_size);
			size_t n = MIN((size_t)(bs - off), uio->uio_resid);
			n = MIN(n, DIP(ip)->di_size - uio->uio_offset);
			if (lbn >= mlbn + mrun) {
				mlbn = lbn;
				mrun = 2 * max;
				if ((err = ffs_bmap_run(ip, lbn, &mbn,
				    &mrun)) != 0)
					break;
				if (mbn == 0)
					mrun = 0;
			}
			bn = mbn == 0 ? 0 : mbn + (lbn - mlbn) * fs->fs_frag;
			if (bn == 0) {
				static const char zeros[512];
				err = uiomove((void *)zeros, MIN(n, sizeof(zeros)),
				    uio);
			} else {
				struct buf *bp;
				bp = getblk(dev, fsbtodb(fs, bn), bs);
				if (!(bp->b_flags & B_DONE) &&
				    (err = bread_more(bp, lbn < last ?
				    ffs_readahead(ip, lbn, (int)MIN((daddr_t)
				    mrun - (lbn - mlbn), last - lbn) - 1,
				    off + uio->uio_resid) : 0)) != 0) {
					brelse(bp);
					break;
				}
				ffs_readnext(ip, lbn, last);
				err = uiomove((char *)bp->b_data + off, n, uio);
				brelse(bp);
			}
			if (err)
				break;
		}
		return err;
	}

	if (ip->i_ump->um_ronly)
		return EROFS;
	if (ioflag & IO_APPEND)
		uio->uio_offset = DIP(ip)->di_size;
	while (uio->uio_resid > 0) {
		daddr_t lbn = lblkno(fs, uio->uio_offset), bn;
		long off = blkoff(fs, uio->uio_offset);
		size_t n = MIN((size_t)(fs->fs_bsize - off), uio->uio_resid);
		uint64_t end = uio->uio_offset + n;

		if ((err = ffs_balloc(ip, uio->uio_offset, (int)n, 0)) != 0)
			break;
		if (end > DIP(ip)->di_size) {
			DIP(ip)->di_size = end;
			ip->i_flag |= IN_MODIFIED;
		}
		if ((err = ffs_bmap(ip, lbn, &bn)) != 0)
			break;
		long bs = blksz(ip, lbn, DIP(ip)->di_size);
		struct buf *bp;
		if (n == (size_t)bs) {		/* all of it: no need to read */
			bp = getblk(dev, fsbtodb(fs, bn), bs);
		} else if ((err = bread(dev, fsbtodb(fs, bn), bs, &bp)) != 0) {
			brelse(bp);
			break;
		}
		err = uiomove((char *)bp->b_data + off, n, uio);
		if (err) {
			if (!(bp->b_flags & B_DONE))	/* half new, half junk */
				BUF_SET(bp, B_INVAL);
			brelse(bp);
			break;
		}
		if (ip->i_ump->um_j != NULL && !S_ISREG(DIP(ip)->di_mode))
			bdwrite_journal(bp);
		else if (ioflag & IO_SYNC)
			bwrite(bp);
		else
			bdwrite_part(bp, off, n);
	}
	ffs_itimes(ip, 0, 1, 1);
	if (ioflag & IO_SYNC) {
		ffs_iupdate(ip);
		/* a directory is written inside a larger operation */
		if (ip->i_ump->um_j != NULL && S_ISREG(DIP(ip)->di_mode))
			ffs_commit(ip->i_ump);
	}
	return err;
}

/* vop_getpages: page faults map the buffer cache's own pages */
int
ffs_getpages(struct vnode *vp, off_t off, int n, paddr_t *pa)
{
	struct inode *ip = VTOI(vp);
	struct fs *fs = ip->i_fs;
	uint64_t size = DIP(ip)->di_size;
	int max = MAXRUN >> fs->fs_bshift, got = 0;

	if (vp->v_type != VREG || fs->fs_bsize < PAGE_SIZE || off < 0)
		return 0;
	while (got < n && (uint64_t)off + PAGE_SIZE <= size) {
		daddr_t lbn = lblkno(fs, off), bn, last = lblkno(fs, size);
		long o = blkoff(fs, off), bs = blksz(ip, lbn, size);
		int adj = max, err = 0;
		struct buf *bp;

		if (ffs_bmap_run(ip, lbn, &bn, &adj) != 0 || bn == 0)
			break;
		bp = getblk(ip->i_ump->um_dev, fsbtodb(fs, bn), bs);
		if (!(bp->b_flags & B_DONE))
			err = bread_more(bp, lbn < last ? ffs_readahead(ip, lbn,
			    (int)MIN((daddr_t)adj, last - lbn) - 1,
			    o + (size_t)(n - got) * PAGE_SIZE) : 0);
		if (err == 0)
			ffs_readnext(ip, lbn, last);
		for (; err == 0 && got < n && o + (long)PAGE_SIZE <= bs;
		    o += PAGE_SIZE, off += PAGE_SIZE)
			pa[got++] = buf_page(bp, o);
		brelse(bp);
		if (err || o < bs)
			break;		/* o < bs: got == n, or a part page */
	}
	return got;
}

/* vop_bmap: where byte off of a regular file is on the disk */
int
ffs_vbmap(struct vnode *vp, off_t off, dev_t *devp, daddr_t *blknop,
    size_t *contigp)
{
	struct inode *ip = VTOI(vp);
	struct fs *fs = ip->i_fs;
	daddr_t lbn, bn;
	int err;

	if (vp->v_type != VREG || off < 0 ||
	    (uint64_t)off >= DIP(ip)->di_size)
		return EINVAL;
	lbn = lblkno(fs, off);
	if ((err = ffs_bmap(ip, lbn, &bn)) != 0)
		return err;
	if (bn == 0)
		return ENXIO;
	long o = blkoff(fs, off);
	*devp = ip->i_ump->um_dev;
	*blknop = fsbtodb(fs, bn) + o / DEV_BSIZE;
	*contigp = (size_t)(blksz(ip, lbn, DIP(ip)->di_size) - o);
	return 0;
}
