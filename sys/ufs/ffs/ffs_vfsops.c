/*
 * FFS2 mount, unmount, sync, statfs, and the mount(2)/unmount(2)
 * system calls (OpenBSD ABI: mount("ffs", dir, flags, &ufs_args)).
 */
#include <sys/systm.h>
#include <sys/namecache.h>
#include <sys/malloc.h>
#include <sys/proc.h>
#include <sys/buf.h>
#include <sys/conf.h>
#include <sys/vnode.h>
#include <sys/statfs.h>
#include <sys/fcntl.h>
#include <sys/disk.h>
#include <machine/cpu.h>
#include <sys/fstrim.h>
#include <ufs/ffs/ffs_var.h>
#include <ufs/ffs/journal.h>

#define MNT_RDONLY_FLAG	0x00000001
#define MNT_UPDATE_FLAG	0x00010000
#define MNT_FORCE_FLAG	0x00080000

void	ffs_specops_init(void);

static void
ffs_stamp(struct fs *fs)
{
	fs->fs_time = nsecrealtime() / 1000000000LL;
}

/* the superblock as it goes to the disk, into buf (SBLOCKSIZE bytes) */
static void
sb_fill(struct fs *fs, void *buf)
{
	struct fs *dfs = buf;

	memset(buf, 0, SBLOCKSIZE);
	memcpy(buf, fs, fs->fs_sbsize);
	/* in-core pointers must not reach the disk */
	dfs->fs_csp = NULL;
	dfs->fs_maxcluster = NULL;
	dfs->fs_contigdirs = NULL;
	dfs->fs_active = NULL;
	dfs->fs_ronly = 0;
	dfs->fs_fmod = 0;
}

/* what ffs_sbupdate() is about to write sums up to this */
uint64_t
ffs_sbsum(struct ffsmount *ump)
{
	struct fs *fs = ump->um_fs;
	void *buf = malloc(SBLOCKSIZE, M_TEMP, M_WAITOK);
	uint64_t sum;

	sb_fill(fs, buf);
	sum = ffsj_sum(FFSJ_SUMINIT, buf, fs->fs_sbsize);
	free(buf, M_TEMP, SBLOCKSIZE);
	return sum;
}

/*
 * Write the cylinder-group summary and the superblock, or with journal give
 * them to the next transaction.  Returns the superblock's sum (0: error).
 */
uint64_t
ffs_sbupdate(struct ffsmount *ump, int journal)
{
	struct fs *fs = ump->um_fs;
	struct buf *bp;
	uint64_t sum;

	/* summary area, in block-sized pieces */
	char *cs = (char *)fs->fs_csp;
	for (int i = 0; i < fs->fs_cssize; i += fs->fs_bsize) {
		int n = MIN(fs->fs_bsize, fs->fs_cssize - i);
		bp = getblk(ump->um_dev, fsbtodb(fs, fs->fs_csaddr +
		    numfrags(fs, i)), fragroundup(fs, n));
		memset(bp->b_data, 0, fragroundup(fs, n));
		memcpy(bp->b_data, cs + i, n);
		BUF_SET(bp, B_DONE);
		if (journal)
			bdwrite_journal(bp);
		else if (bwrite(bp) != 0)
			return 0;
	}
	fs->fs_fmod = 0;
	bp = getblk(ump->um_dev, SBLOCK_UFS2 / DEV_BSIZE, SBLOCKSIZE);
	sb_fill(fs, bp->b_data);
	sum = ffsj_sum(FFSJ_SUMINIT, bp->b_data, fs->fs_sbsize);
	BUF_SET(bp, B_DONE);
	if (journal)
		bdwrite_journal(bp);
	else if (bwrite(bp) != 0)
		return 0;
	return sum;
}

/* Every changed inode into its buffer.  The mount lock is held for itself. */
void
ffs_flush_inodes(struct ffsmount *ump)
{
	struct mount *mp = ump->um_mount;
	struct inode *ip;
	u_int passes = 0;

	/*
	 * ffs_iupdate can sleep in bread, and meanwhile another thread can
	 * free that inode (last close of a removed file) or others: hold a
	 * vnode reference across the write and rescan the list after any
	 * write that may have slept.  An inode whose write fails keeps
	 * IN_MODIFIED, so the passes are capped.
	 */
	/*
	 * The exclusive mount lock is held, but an inactive that keeps its
	 * inode cached trims the list under mnt_vmtx alone: walk under it
	 * and pin (v_holdcnt) the inode across the write.
	 */
again:
	mtx_enter(&mp->mnt_vmtx);
	TAILQ_FOREACH(ip, &ump->um_inodes, i_list) {
		struct vnode *vp = ip->i_vnode;

		if (!(ip->i_flag & IN_MODIFIED))
			continue;
		vp->v_holdcnt++;
		mtx_leave(&mp->mnt_vmtx);
		ffs_iupdate(ip);
		vinact_done(vp);
		if (++passes <= ump->um_ninodes)
			goto again;
		mtx_enter(&mp->mnt_vmtx);
		break;
	}
	mtx_leave(&mp->mnt_vmtx);
}

static int
ffs_sync(struct mount *mp)
{
	struct ffsmount *ump = mp->mnt_data;

	if (ump->um_ronly)
		return 0;
	if (ump->um_j != NULL) {
		ffs_commit(ump);
		return 0;
	}
	ffs_flush_inodes(ump);
	bflush(ump->um_dev);
	if (ump->um_fs->fs_fmod) {
		ffs_stamp(ump->um_fs);
		ffs_sbupdate(ump, 0);
	}
	return 0;
}

/* everything home and the file system marked clean */
static void
ffs_clean(struct ffsmount *ump)
{
	ffs_sync(ump->um_mount);
	bflush(ump->um_dev);	/* what the commit left in the cache */
	ump->um_fs->fs_clean = 1;
	ffs_stamp(ump->um_fs);
	ffs_sbupdate(ump, 0);
	bflush(ump->um_dev);
	ffs_journal_stop(ump);
}

static int
ffs_trim(struct mount *mp, struct fs_trim *t)
{
	struct ffsmount *ump = mp->mnt_data;
	int err;

	t->bytes = 0;
	t->runs = 0;
	if (ump->um_ronly)
		return EROFS;
	if (t->group >= (uint32_t)ump->um_fs->fs_ncg)
		return ENOENT;
	/* the second one tells whether all of it has worked */
	ffs_sync(mp);
	if ((err = bflush(ump->um_dev)) != 0)
		return err;
	return ffs_trimgroup(ump, t);
}

/* reboot/halt: write everything and mark the file system clean */
static int
ffs_shutdown(struct mount *mp)
{
	struct ffsmount *ump = mp->mnt_data;
	int n;

	if (ump->um_ronly)
		return 0;
	if ((n = ffs_reap_unlinked(ump)) > 0)
		printf("ffs: freed %d removed-but-open file%s on %s\n", n,
		    n == 1 ? "" : "s", mp->mnt_on);
	ffs_clean(ump);
	return 0;
}

static int
ffs_statfs(struct mount *mp, void *arg)
{
	struct statfs *sf = arg;
	struct fs *fs = ((struct ffsmount *)mp->mnt_data)->um_fs;

	sf->f_bsize = fs->fs_fsize;
	sf->f_iosize = fs->fs_bsize;
	sf->f_blocks = fs->fs_dsize;
	/* with what waits for a commit to be free */
	uint64_t pending = ffs_journal_pending(mp->mnt_data);

	sf->f_bfree = blkstofrags(fs, fs->fs_cstotal.cs_nbfree) +
	    fs->fs_cstotal.cs_nffree + pending;
	sf->f_bavail = freespace(fs, fs->fs_minfree) + pending;
	sf->f_files = (uint64_t)fs->fs_ncg * fs->fs_ipg - ROOTINO;
	sf->f_ffree = sf->f_favail = fs->fs_cstotal.cs_nifree;
	sf->f_namemax = MAXNAMLEN;
	if (((struct ffsmount *)mp->mnt_data)->um_ronly)
		sf->f_flags |= MNT_RDONLY_FLAG;
	return 0;
}

static int
ffs_unmount(struct mount *mp)
{
	struct ffsmount *ump = mp->mnt_data;
	struct inode *ip, *nip;

	/* busy if anything but the root vnode is referenced or pinned */
	mtx_enter(&mp->mnt_vmtx);
	TAILQ_FOREACH(ip, &ump->um_inodes, i_list)
		if ((ip->i_vnode != mp->mnt_root &&
		    ip->i_vnode->v_usecount > 0) || ip->i_vnode->v_holdcnt) {
			mtx_leave(&mp->mnt_vmtx);
			return EBUSY;
		}
	if (mp->mnt_root->v_usecount > 1) {
		mtx_leave(&mp->mnt_vmtx);
		return EBUSY;
	}
	mtx_leave(&mp->mnt_vmtx);
	nc_purge(ump);
	if (!ump->um_ronly)
		ffs_clean(ump);
	binval(ump->um_dev);
	for (ip = TAILQ_FIRST(&ump->um_inodes); ip; ip = nip) {
		nip = TAILQ_NEXT(ip, i_list);
		free(ip->i_vnode, M_DEVBUF, sizeof(struct vnode));
		free(ip, M_DEVBUF, sizeof(*ip));
	}
	free(ump->um_fs->fs_csp, M_DEVBUF, 0);
	free(ump->um_fs->fs_maxcluster, M_DEVBUF, 0);
	free(ump->um_trimmed, M_DEVBUF, 0);
	free(ump->um_fs, M_DEVBUF, 0);
	free(ump->um_ihash, M_DEVBUF, 0);
	free(ump, M_DEVBUF, sizeof(*ump));
	return 0;
}

/* Mount the FFS2 file system on block device dev. */
int
ffs_mountfs(dev_t dev, int ronly, const char *from, struct mount **mpp)
{
	static int inited;
	struct ffsmount *ump;
	struct mount *mp;
	struct buf *bp;
	struct fs *fs;
	uint64_t *orphan = NULL;
	uint32_t norphan = 0;
	int err;

	if (!inited) {
		ffs_specops_init();
		inited = 1;
	}
	/* a read-write mount on a disk that drops writes destroys it */
	if (!ronly && disk_isreadonly(dev))
		return EROFS;
	if (!ronly)
		norphan = ffs_journal_replay(dev, from, &orphan);
	if ((err = bread(dev, SBLOCK_UFS2 / DEV_BSIZE, SBLOCKSIZE, &bp)) != 0) {
		brelse(bp);
		return err;
	}
	fs = bp->b_data;
	if (fs->fs_magic != FS_UFS2_MAGIC || fs->fs_bsize > MAXBSIZE ||
	    fs->fs_sbsize > SBLOCKSIZE || fs->fs_bsize < (int)sizeof(struct fs) ||
	    fs->fs_frag < 1 || fs->fs_frag > MAXFRAG) {
		brelse(bp);
		return EINVAL;		/* not FFS2 */
	}
	if (!ronly && !fs->fs_clean) {
		printf("ffs: %s not clean; run fsck_ffs (mounting read-only)\n",
		    from);
		ronly = 1;
	}
	ump = malloc(sizeof(*ump), M_DEVBUF, M_WAITOK | M_ZERO);
	/* at least as many chains as inodes: each step along one is a cache
	 * miss under a spin lock */
	for (ump->um_ihashmask = 1; ump->um_ihashmask < ffs_icache_max();)
		ump->um_ihashmask <<= 1;
	ump->um_ihash = malloc(ump->um_ihashmask * sizeof(*ump->um_ihash),
	    M_DEVBUF, M_WAITOK | M_ZERO);
	ump->um_ihashmask--;
	ump->um_fs = malloc(fs->fs_sbsize, M_DEVBUF, M_WAITOK);
	memcpy(ump->um_fs, fs, fs->fs_sbsize);
	BUF_SET(bp, B_INVAL);
	brelse(bp);
	fs = ump->um_fs;
	ump->um_dev = dev;
	ump->um_ronly = ronly;
	TAILQ_INIT(&ump->um_inodes);
	fs->fs_maxcluster = NULL;	/* on-disk garbage until set below */

	/* cylinder group summary */
	fs->fs_csp = malloc(roundup(fs->fs_cssize, fs->fs_fsize), M_DEVBUF,
	    M_WAITOK | M_ZERO);
	for (int i = 0; i < fs->fs_cssize; i += fs->fs_bsize) {
		int n = MIN(fs->fs_bsize, fs->fs_cssize - i);
		if ((err = bread(dev, fsbtodb(fs, fs->fs_csaddr +
		    numfrags(fs, i)), fragroundup(fs, n), &bp)) != 0) {
			brelse(bp);
			goto bad;
		}
		memcpy((char *)fs->fs_csp + i, bp->b_data, n);
		brelse(bp);
	}
	fs->fs_maxcluster = malloc(fs->fs_ncg * sizeof(int32_t), M_DEVBUF,
	    M_WAITOK);
	for (int i = 0; i < fs->fs_ncg; i++)
		fs->fs_maxcluster[i] = fs->fs_contigsumsize;
	fs->fs_contigdirs = NULL;
	fs->fs_active = NULL;
	fs->fs_ronly = ronly;
	fs->fs_fmod = 0;

	mp = malloc(sizeof(*mp), M_DEVBUF, M_WAITOK | M_ZERO);
	mount_init(mp);
	mp->mnt_type = "ffs";
	mp->mnt_data = ump;
	mp->mnt_dev = dev;
	mp->mnt_flag = ronly ? MNT_RDONLY_FLAG : 0;
	mp->mnt_statfs = ffs_statfs;
	mp->mnt_sync = ffs_sync;
	mp->mnt_unmount = ffs_unmount;
	mp->mnt_shutdown = ffs_shutdown;
	mp->mnt_trim = ffs_trim;
	strlcpy(mp->mnt_from, from, sizeof(mp->mnt_from));
	ump->um_mount = mp;
	if ((err = ffs_iget(ump, ROOTINO, &mp->mnt_root)) != 0) {
		free(mp, M_DEVBUF, sizeof(*mp));
		goto bad;
	}
	if (!ronly)
		ffs_journal_start(ump);	/* dirty while mounted read-write */
	/* removed files that were still open: their last close is now */
	for (uint32_t i = 0; i < norphan && !ronly; i++) {
		struct vnode *vp;

		if (ffs_iget(ump, orphan[i], &vp) == 0)
			vrele(vp);
	}
	if (orphan != NULL)
		free(orphan, M_TEMP, 0);
	*mpp = mp;
	return 0;
bad:
	free(fs->fs_csp, M_DEVBUF, 0);
	free(fs->fs_maxcluster, M_DEVBUF, 0);
	free(fs, M_DEVBUF, 0);
	free(ump->um_ihash, M_DEVBUF, 0);
	free(ump, M_DEVBUF, sizeof(*ump));
	return err;
}

/* ---- system calls ---- */

#define SYSARGS	struct proc *p, uint64_t *args, register_t *retval

int vn_open(struct proc *, int, const char *, int, mode_t, struct vnode **);

int
sys_mount(SYSARGS)
{
	char type[16], *path = malloc(MAXPATHLEN, M_TEMP, M_WAITOK);
	char *spec = malloc(MAXPATHLEN, M_TEMP, M_WAITOK);
	int flags = (int)args[2], err;
	struct nameidata nd;
	struct vnode *dvp = NULL;
	struct mount *mp;
	void *ufsp;

	if ((err = suser(p)) != 0)
		goto out;
	if ((err = copyinstr((void *)args[0], type, sizeof(type), NULL)) ||
	    (err = copyinstr((void *)args[1], path, MAXPATHLEN, NULL)))
		goto out;
	if (strcmp(type, "ffs") != 0) {
		err = EOPNOTSUPP;
		goto out;
	}
	if (flags & MNT_UPDATE_FLAG) {
		err = EOPNOTSUPP;	/* rw<->ro remount: not yet */
		goto out;
	}
	/* struct ufs_args starts with char *fspec */
	if ((err = copyin((void *)args[3], &ufsp, sizeof(ufsp))) != 0 ||
	    (err = copyinstr(ufsp, spec, MAXPATHLEN, NULL)) != 0)
		goto out;
	ndinit(&nd, LOOKUP, FOLLOW, p, AT_FDCWD, spec);
	if ((err = namei(&nd)) != 0)
		goto out;
	if (nd.ni_vp->v_type != VBLK) {
		nddone(&nd);
		err = ENOTBLK;
		goto out;
	}
	dev_t dev = nd.ni_vp->v_rdev;
	nddone(&nd);
	const struct bdevsw *bs = bdevsw_lookup(dev);
	if (bs == NULL || (bs->d_open && (err = bs->d_open(dev, FREAD |
	    ((flags & MNT_RDONLY_FLAG) ? 0 : FWRITE), p)) != 0)) {
		err = err ? err : ENXIO;
		goto out;
	}
	{
		struct mount *m;
		TAILQ_FOREACH(m, &mountlist, mnt_list)
			if (m->mnt_dev == dev && m->mnt_type &&
			    strcmp(m->mnt_type, "ffs") == 0) {
				err = EBUSY;
				goto out;
			}
	}
	ndinit(&nd, LOOKUP, FOLLOW, p, AT_FDCWD, path);
	if ((err = namei(&nd)) != 0)
		goto out;
	dvp = nd.ni_vp;
	nd.ni_vp = NULL;
	nddone(&nd);
	if (dvp->v_type != VDIR) {
		err = ENOTDIR;
		goto out;
	}
	if (dvp->v_mountedhere) {
		err = EBUSY;
		goto out;
	}
	if ((err = ffs_mountfs(dev, (flags & MNT_RDONLY_FLAG) != 0, spec,
	    &mp)) != 0)
		goto out;
	strlcpy(mp->mnt_on, path, sizeof(mp->mnt_on));
	err = vfs_mount(dvp, mp);
out:
	if (dvp)
		vrele(dvp);
	free(path, M_TEMP, MAXPATHLEN);
	free(spec, M_TEMP, MAXPATHLEN);
	return err;
}

int
sys_unmount(SYSARGS)
{
	char *path = malloc(MAXPATHLEN, M_TEMP, M_WAITOK);
	struct nameidata nd;
	struct mount *mp;
	int err;

	if ((err = suser(p)) != 0 ||
	    (err = copyinstr((void *)args[0], path, MAXPATHLEN, NULL)) != 0)
		goto out;
	ndinit(&nd, LOOKUP, FOLLOW, p, AT_FDCWD, path);
	if ((err = namei(&nd)) != 0)
		goto out;
	struct vnode *vp = nd.ni_vp;
	if (!(vp->v_flag & VROOT) || vp->v_mount == NULL ||
	    vp->v_mount->mnt_vnodecovered == NULL) {
		nddone(&nd);
		err = EINVAL;
		goto out;
	}
	mp = vp->v_mount;
	nddone(&nd);
	if (mp->mnt_unmount == NULL) {
		err = EOPNOTSUPP;
		goto out;
	}
	struct vnode *covered = mp->mnt_vnodecovered;
	srw_enter(&vfs_mountlock);
	srw_enter(&mp->mnt_lock);
	p->p_fsdepth++;
	err = mp->mnt_unmount(mp);
	p->p_fsdepth--;
	srw_exit(&mp->mnt_lock);
	if (err) {
		srw_exit(&vfs_mountlock);
		goto out;
	}
	covered->v_mountedhere = NULL;
	TAILQ_REMOVE(&mountlist, mp, mnt_list);
	srw_exit(&vfs_mountlock);
	vrele(covered);
	free(mp, M_DEVBUF, sizeof(*mp));
out:
	free(path, M_TEMP, MAXPATHLEN);
	return err;
}
