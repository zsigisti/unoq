/*
 * FFS2 vnode operations and directories.
 *
 * Directories are arrays of DIRBLKSIZ (512-byte) chunks of struct
 * direct records; a record's d_reclen may exceed its DIRSIZ, the slack
 * being free space for later entries.  A record never crosses a chunk.
 */
#include <sys/systm.h>
#include <sys/namecache.h>
#include <sys/malloc.h>
#include <sys/proc.h>
#include <sys/buf.h>
#include <sys/vnode.h>
#include <sys/uio.h>
#include <sys/stat.h>
#include <sys/dirent.h>
#include <sys/poll.h>
#include <sys/fcntl.h>
#include <machine/cpu.h>
#include <ufs/ffs/ffs_var.h>

/* ---- directory chunk I/O through the file path ---- */

static int
dir_io(struct inode *dp, off_t off, void *buf, int rw)
{
	struct iovec iov = { buf, DIRBLKSIZ };
	struct uio uio = { &iov, 1, off, DIRBLKSIZ, UIO_SYSSPACE, rw, curproc };
	int err = ffs_rdwr(dp, &uio, 0);

	if (err == 0 && uio.uio_resid != 0)
		err = EIO;
	return err;
}

static int
dtype_of(mode_t m)
{
	return IFTODT(m);
}

/* name cache key of a directory, and invalidation of one of its names */
#define NC_DIR(dp)	(dp)->i_ump, (dp)->i_number, (uint32_t)DIP(dp)->di_gen

static void
dir_changed(struct inode *dp, const char *name, size_t len)
{
	dp->i_ncver++;
	nc_remove(NC_DIR(dp), name, len);
}

/* Find name in dp.  *offp = byte offset of its record. */
static int
dir_find(struct inode *dp, const char *name, size_t len, ino_t *inop,
    off_t *offp)
{
	char *buf = malloc(DIRBLKSIZ, M_TEMP, M_WAITOK);
	int err = ENOENT;

	for (off_t off = 0; (uint64_t)off < DIP(dp)->di_size;
	    off += DIRBLKSIZ) {
		if ((err = dir_io(dp, off, buf, UIO_READ)) != 0)
			break;
		err = ENOENT;
		for (int o = 0; o < DIRBLKSIZ;) {
			struct direct *ep = (struct direct *)(buf + o);
			if (ep->d_reclen < DIRECTSIZ(0) ||
			    o + ep->d_reclen > DIRBLKSIZ) {
				printf("ffs: inode %llu: bad directory chunk at "
				    "%lld\n", (unsigned long long)dp->i_number,
				    (long long)off);
				free(buf, M_TEMP, DIRBLKSIZ);
				return EIO;
			}
			if (ep->d_ino && ep->d_namlen == len &&
			    memcmp(ep->d_name, name, len) == 0) {
				*inop = ep->d_ino;
				if (offp)
					*offp = off + o;
				free(buf, M_TEMP, DIRBLKSIZ);
				return 0;
			}
			o += ep->d_reclen;
		}
	}
	free(buf, M_TEMP, DIRBLKSIZ);
	return err;
}

static int
dir_enter(struct inode *dp, const char *name, size_t len, ino_t ino, int type)
{
	char *buf = malloc(DIRBLKSIZ, M_TEMP, M_WAITOK);
	int need = DIRECTSIZ(len), err;
	off_t off;

	dir_changed(dp, name, len);	/* drops a cached "not there" */
	for (off = 0; (uint64_t)off < DIP(dp)->di_size; off += DIRBLKSIZ) {
		if ((err = dir_io(dp, off, buf, UIO_READ)) != 0)
			goto out;
		for (int o = 0; o < DIRBLKSIZ;) {
			struct direct *ep = (struct direct *)(buf + o);
			int used = ep->d_ino ? DIRSIZ(ep) : 0;
			if (ep->d_reclen - used >= need) {
				struct direct *np = ep;
				if (used) {
					np = (struct direct *)(buf + o + used);
					np->d_reclen = ep->d_reclen - used;
					ep->d_reclen = used;
				}
				np->d_ino = ino;
				np->d_type = type;
				np->d_namlen = len;
				memcpy(np->d_name, name, len);
				memset(np->d_name + len, 0, need -
				    offsetof(struct direct, d_name) - len);
				err = dir_io(dp, off, buf, UIO_WRITE);
				goto out;
			}
			o += ep->d_reclen;
		}
	}
	/* no room: append a chunk */
	memset(buf, 0, DIRBLKSIZ);
	struct direct *np = (struct direct *)buf;
	np->d_ino = ino;
	np->d_type = type;
	np->d_namlen = len;
	np->d_reclen = DIRBLKSIZ;
	memcpy(np->d_name, name, len);
	err = dir_io(dp, off, buf, UIO_WRITE);
out:
	free(buf, M_TEMP, DIRBLKSIZ);
	if (err == 0)
		ffs_itimes(dp, 0, 1, 1);
	return err;
}

static int
dir_remove(struct inode *dp, const char *name, size_t len)
{
	char *buf = malloc(DIRBLKSIZ, M_TEMP, M_WAITOK);
	ino_t ino;
	off_t at;
	int err;

	dir_changed(dp, name, len);
	if ((err = dir_find(dp, name, len, &ino, &at)) != 0)
		goto out;
	off_t chunk = at - at % DIRBLKSIZ;
	if ((err = dir_io(dp, chunk, buf, UIO_READ)) != 0)
		goto out;
	int o = at % DIRBLKSIZ, prev = -1;
	for (int p = 0; p < o;) {
		prev = p;
		p += ((struct direct *)(buf + p))->d_reclen;
	}
	struct direct *ep = (struct direct *)(buf + o);
	if (prev < 0)
		ep->d_ino = 0;		/* first in chunk: just mark free */
	else
		((struct direct *)(buf + prev))->d_reclen += ep->d_reclen;
	err = dir_io(dp, chunk, buf, UIO_WRITE);
	if (err == 0)
		ffs_itimes(dp, 0, 1, 1);
out:
	free(buf, M_TEMP, DIRBLKSIZ);
	return err;
}

static int
dir_empty(struct inode *dp)
{
	char *buf = malloc(DIRBLKSIZ, M_TEMP, M_WAITOK);
	int empty = 1;

	for (off_t off = 0; empty && (uint64_t)off < DIP(dp)->di_size;
	    off += DIRBLKSIZ) {
		if (dir_io(dp, off, buf, UIO_READ) != 0) {
			empty = 0;
			break;
		}
		for (int o = 0; o < DIRBLKSIZ;) {
			struct direct *ep = (struct direct *)(buf + o);
			if (ep->d_reclen == 0)
				break;
			if (ep->d_ino && !(ep->d_namlen == 1 &&
			    ep->d_name[0] == '.') && !(ep->d_namlen == 2 &&
			    ep->d_name[0] == '.' && ep->d_name[1] == '.')) {
				empty = 0;
				break;
			}
			o += ep->d_reclen;
		}
	}
	free(buf, M_TEMP, DIRBLKSIZ);
	return empty;
}

static int
dir_set_dotdot(struct inode *dp, ino_t parent)
{
	char *buf = malloc(DIRBLKSIZ, M_TEMP, M_WAITOK);
	int err;

	dir_changed(dp, "..", 2);
	err = dir_io(dp, 0, buf, UIO_READ);
	if (err == 0) {
		struct direct *dot = (struct direct *)buf;
		struct direct *dd = (struct direct *)(buf + dot->d_reclen);
		dd->d_ino = parent;
		err = dir_io(dp, 0, buf, UIO_WRITE);
	}
	free(buf, M_TEMP, DIRBLKSIZ);
	return err;
}

/* ---- vnode operations ---- */

static int
ffs_lookup(struct vnode *dvp, struct componentname *cn, struct vnode **vpp)
{
	struct inode *dp = VTOI(dvp);
	ino_t ino;
	uint64_t cached;
	uint32_t ver = dp->i_ncver;
	int err;

	if (nc_lookup(NC_DIR(dp), cn->cn_nameptr, cn->cn_namelen, &cached)) {
		if (cached == 0)
			return ENOENT;
		ino = cached;
	} else {
		err = dir_find(dp, cn->cn_nameptr, cn->cn_namelen, &ino, NULL);
		/* cache it unless the directory changed while we read it */
		if (dp->i_ncver == ver && (err == 0 || err == ENOENT))
			nc_enter(NC_DIR(dp), cn->cn_nameptr, cn->cn_namelen,
			    err ? 0 : ino);
		if (err)
			return err;
	}
	if (ino == dp->i_number) {
		vref(dvp);
		*vpp = dvp;
		return 0;
	}
	return ffs_iget(dp->i_ump, ino, vpp);
}

static int
new_inode(struct inode *dp, mode_t mode, struct inode **ipp)
{
	struct vnode *vp;
	ino_t ino;
	int err;

	if (dp->i_ump->um_ronly)
		return EROFS;
	if ((err = ffs_ialloc(dp, mode, &ino)) != 0)
		return err;
	if ((err = ffs_iget(dp->i_ump, ino, &vp)) != 0)
		return err;
	struct inode *ip = VTOI(vp);
	int32_t gen = DIP(ip)->di_gen;
	if (DIP(ip)->di_mode != 0) {
		/* never reuse a live inode: that would merge two files */
		printf("ffs: allocated inode %llu in use (mode %o); run fsck_ffs\n",
		    (unsigned long long)ino, DIP(ip)->di_mode);
		vrele(vp);
		return EIO;
	}
	memset(DIP(ip), 0, sizeof(*DIP(ip)));
	DIP(ip)->di_gen = gen + 1 ? gen + 1 : 1;	/* new life: new generation */
	DIP(ip)->di_mode = mode;
	DIP(ip)->di_uid = curproc->p_ucred->cr_uid;
	DIP(ip)->di_gid = DIP(dp)->di_gid;
	DIP(ip)->di_nlink = 1;
	ffs_itimes(ip, 1, 1, 1);
	DIP(ip)->di_birthtime = DIP(ip)->di_ctime;
	DIP(ip)->di_birthnsec = DIP(ip)->di_ctimensec;
	*ipp = ip;
	return 0;
}

static int
ffs_create(struct vnode *dvp, struct componentname *cn, struct vattr *va,
    struct vnode **vpp)
{
	struct inode *dp = VTOI(dvp), *ip;
	mode_t mode = vttoif(va->va_type) | (va->va_mode & ALLPERMS);
	int err;

	if (DIP(dp)->di_nlink <= 0)
		return ENOENT;
	if ((err = new_inode(dp, mode, &ip)) != 0)
		return err;
	struct vnode *vp = ip->i_vnode;
	vp->v_type = va->va_type;
	if (va->va_type == VCHR || va->va_type == VBLK) {
		extern struct vops ffs_specops;
		DIP(ip)->di_db[0] = va->va_rdev;
		vp->v_rdev = va->va_rdev;
		vp->v_op = &ffs_specops;
	}
	if (va->va_type == VDIR) {
		/* ".", ".." */
		char *buf = malloc(DIRBLKSIZ, M_TEMP, M_WAITOK | M_ZERO);
		struct direct *d = (struct direct *)buf;
		d->d_ino = ip->i_number;
		d->d_type = DT_DIR;
		d->d_namlen = 1;
		d->d_name[0] = '.';
		d->d_reclen = DIRECTSIZ(1);
		struct direct *dd = (struct direct *)(buf + d->d_reclen);
		dd->d_ino = dp->i_number;
		dd->d_type = DT_DIR;
		dd->d_namlen = 2;
		dd->d_name[0] = dd->d_name[1] = '.';
		dd->d_reclen = DIRBLKSIZ - d->d_reclen;
		DIP(ip)->di_nlink = 2;
		err = dir_io(ip, 0, buf, UIO_WRITE);
		free(buf, M_TEMP, DIRBLKSIZ);
		if (err)
			goto bad;
		DIP(dp)->di_nlink++;
		dp->i_flag |= IN_MODIFIED;
	}
	if ((err = dir_enter(dp, cn->cn_nameptr, cn->cn_namelen, ip->i_number,
	    dtype_of(mode))) != 0) {
		if (va->va_type == VDIR)
			DIP(dp)->di_nlink--;
		goto bad;
	}
	ffs_iupdate(ip);
	ffs_iupdate(dp);
	*vpp = vp;
	return 0;
bad:
	DIP(ip)->di_nlink = 0;
	vrele(vp);
	return err;
}

static int
ffs_remove(struct vnode *dvp, struct componentname *cn, struct vnode *vp)
{
	struct inode *dp = VTOI(dvp), *ip = VTOI(vp);
	int err;

	if (vp->v_type == VDIR)
		return EISDIR;
	if ((err = dir_remove(dp, cn->cn_nameptr, cn->cn_namelen)) != 0)
		return err;
	DIP(ip)->di_nlink--;
	ffs_itimes(ip, 0, 0, 1);
	ffs_iupdate(ip);
	ffs_iupdate(dp);
	return 0;
}

static int
ffs_rmdir(struct vnode *dvp, struct componentname *cn, struct vnode *vp)
{
	struct inode *dp = VTOI(dvp), *ip = VTOI(vp);
	int err;

	if (vp->v_type != VDIR)
		return ENOTDIR;
	if (vp == dvp || (vp->v_flag & VROOT) || vp->v_mountedhere)
		return EBUSY;
	if (!dir_empty(ip))
		return ENOTEMPTY;
	if ((err = dir_remove(dp, cn->cn_nameptr, cn->cn_namelen)) != 0)
		return err;
	DIP(dp)->di_nlink--;
	DIP(ip)->di_nlink = 0;
	ffs_itimes(dp, 0, 1, 1);
	ffs_iupdate(dp);
	return ffs_truncate(ip, 0);
}

static int
ffs_link(struct vnode *dvp, struct componentname *cn, struct vnode *vp)
{
	struct inode *dp = VTOI(dvp), *ip = VTOI(vp);
	int err;

	if (vp->v_mount != dvp->v_mount)
		return EXDEV;
	if (vp->v_type == VDIR)
		return EPERM;
	if (DIP(ip)->di_nlink >= 32767)
		return EMLINK;
	if ((err = dir_enter(dp, cn->cn_nameptr, cn->cn_namelen, ip->i_number,
	    dtype_of(DIP(ip)->di_mode))) != 0)
		return err;
	DIP(ip)->di_nlink++;
	ffs_itimes(ip, 0, 0, 1);
	ffs_iupdate(ip);
	return 0;
}

/* is directory a an ancestor of (or equal to) directory d? */
static int
is_ancestor(struct inode *a, struct inode *d)
{
	ino_t ino = d->i_number;
	int depth = 0;

	while (ino != ROOTINO && depth++ < 1024) {
		struct vnode *vp;
		struct inode *ip;
		ino_t up;
		if (ino == a->i_number)
			return 1;
		if (ffs_iget(a->i_ump, ino, &vp) != 0)
			return 0;
		ip = VTOI(vp);
		int err = dir_find(ip, "..", 2, &up, NULL);
		vrele(vp);
		if (err)
			return 0;
		ino = up;
	}
	return ino == a->i_number;
}

static int
ffs_rename(struct vnode *fdvp, struct componentname *fcn, struct vnode *fvp,
    struct vnode *tdvp, struct componentname *tcn, struct vnode *tvp)
{
	struct inode *fdp = VTOI(fdvp), *tdp = VTOI(tdvp), *ip = VTOI(fvp);
	int isdir = fvp->v_type == VDIR, err;

	if (fdvp->v_mount != tdvp->v_mount || fvp->v_mount != tdvp->v_mount)
		return EXDEV;
	if (tvp == fvp)
		return 0;
	if (isdir && fdp != tdp && is_ancestor(ip, tdp))
		return EINVAL;
	if (tvp) {
		if (tvp->v_type == VDIR) {
			if (!isdir)
				return EISDIR;
			if ((err = ffs_rmdir(tdvp, tcn, tvp)) != 0)
				return err;
		} else {
			if (isdir)
				return ENOTDIR;
			if ((err = ffs_remove(tdvp, tcn, tvp)) != 0)
				return err;
		}
	}
	/* link first so a crash leaves two names rather than none */
	DIP(ip)->di_nlink++;
	if ((err = dir_enter(tdp, tcn->cn_nameptr, tcn->cn_namelen,
	    ip->i_number, dtype_of(DIP(ip)->di_mode))) != 0) {
		DIP(ip)->di_nlink--;
		return err;
	}
	if ((err = dir_remove(fdp, fcn->cn_nameptr, fcn->cn_namelen)) != 0)
		return err;
	DIP(ip)->di_nlink--;
	if (isdir && fdp != tdp) {
		dir_set_dotdot(ip, tdp->i_number);
		DIP(fdp)->di_nlink--;
		DIP(tdp)->di_nlink++;
		fdp->i_flag |= IN_MODIFIED;
		tdp->i_flag |= IN_MODIFIED;
	}
	ffs_itimes(ip, 0, 0, 1);
	ffs_iupdate(ip);
	ffs_iupdate(fdp);
	ffs_iupdate(tdp);
	return 0;
}

static int
ffs_symlink(struct vnode *dvp, struct componentname *cn, struct vattr *va,
    const char *target, struct vnode **vpp)
{
	struct vattr lva = *va;
	struct vnode *vp;
	size_t n = strlen(target);
	int err;

	lva.va_type = VLNK;
	if ((err = ffs_create(dvp, cn, &lva, &vp)) != 0)
		return err;
	struct inode *ip = VTOI(vp);
	if (n < (size_t)ip->i_fs->fs_maxsymlinklen) {
		memcpy(DIP(ip)->di_db, target, n);	/* lives in the inode */
		DIP(ip)->di_size = n;
		ip->i_flag |= IN_MODIFIED;
	} else {
		struct iovec iov = { (void *)target, n };
		struct uio uio = { &iov, 1, 0, n, UIO_SYSSPACE, UIO_WRITE,
		    curproc };
		err = ffs_rdwr(ip, &uio, 0);
	}
	ffs_iupdate(ip);
	if (err) {
		vrele(vp);
		return err;
	}
	*vpp = vp;
	return 0;
}

static int
ffs_readlink(struct vnode *vp, struct uio *uio)
{
	struct inode *ip = VTOI(vp);
	uint64_t n = DIP(ip)->di_size;

	if (n < (uint64_t)ip->i_fs->fs_maxsymlinklen && DIP(ip)->di_blocks == 0)
		return uiomove(DIP(ip)->di_db, MIN(n, uio->uio_resid), uio);
	return ffs_rdwr(ip, uio, 0);
}

static int
ffs_read(struct vnode *vp, struct uio *uio, int ioflag)
{
	if (vp->v_type == VDIR)
		return EISDIR;
	return ffs_rdwr(VTOI(vp), uio, ioflag);
}

static int
ffs_write(struct vnode *vp, struct uio *uio, int ioflag)
{
	if (vp->v_type != VREG)
		return EISDIR;
	return ffs_rdwr(VTOI(vp), uio, ioflag);
}

static int
ffs_getattr(struct vnode *vp, struct vattr *va)
{
	struct inode *ip = VTOI(vp);
	struct ufs2_dinode *d = DIP(ip);

	memset(va, 0, sizeof(*va));
	va->va_type = vp->v_type;
	va->va_mode = d->di_mode & ALLPERMS;
	va->va_nlink = d->di_nlink;
	va->va_uid = d->di_uid;
	va->va_gid = d->di_gid;
	va->va_fsid = ip->i_ump->um_dev;
	va->va_fileid = ip->i_number;
	va->va_size = d->di_size;
	va->va_blocksize = ip->i_fs->fs_bsize;
	va->va_atime.tv_sec = d->di_atime;
	va->va_atime.tv_nsec = d->di_atimensec;
	va->va_mtime.tv_sec = d->di_mtime;
	va->va_mtime.tv_nsec = d->di_mtimensec;
	va->va_ctime.tv_sec = d->di_ctime;
	va->va_ctime.tv_nsec = d->di_ctimensec;
	va->va_rdev = (vp->v_type == VCHR || vp->v_type == VBLK) ?
	    (dev_t)d->di_db[0] : 0;
	va->va_bytes = dbtob(d->di_blocks);
	va->va_flags = d->di_flags;
	return 0;
}

static int
ffs_setattr(struct vnode *vp, struct vattr *va)
{
	struct inode *ip = VTOI(vp);
	struct ufs2_dinode *d = DIP(ip);
	int err;

	if (ip->i_ump->um_ronly)
		return EROFS;
	if (va->va_mode != (mode_t)VNOVAL)
		d->di_mode = (d->di_mode & S_IFMT) | (va->va_mode & ALLPERMS);
	if (va->va_uid != (uid_t)VNOVAL)
		d->di_uid = va->va_uid;
	if (va->va_gid != (gid_t)VNOVAL)
		d->di_gid = va->va_gid;
	if (va->va_flags != (u_int)VNOVAL)
		d->di_flags = va->va_flags;
	if (va->va_size != VNOVAL) {
		if (vp->v_type == VDIR)
			return EISDIR;
		if (vp->v_type == VREG &&
		    (err = ffs_truncate(ip, va->va_size)) != 0)
			return err;
	}
	if (va->va_atime.tv_nsec != VNOVAL) {
		d->di_atime = va->va_atime.tv_sec;
		d->di_atimensec = va->va_atime.tv_nsec;
	}
	if (va->va_mtime.tv_nsec != VNOVAL) {
		d->di_mtime = va->va_mtime.tv_sec;
		d->di_mtimensec = va->va_mtime.tv_nsec;
	}
	ffs_itimes(ip, 0, 0, 1);
	return ffs_iupdate(ip);
}

static int
ffs_readdir(struct vnode *vp, struct uio *uio, int *eofp)
{
	struct inode *dp = VTOI(vp);
	char *buf = malloc(DIRBLKSIZ, M_TEMP, M_WAITOK);
	off_t off = uio->uio_offset;
	int err = 0;

	*eofp = 0;
	if (vp->v_type != VDIR) {
		free(buf, M_TEMP, DIRBLKSIZ);
		return ENOTDIR;
	}
	while ((uint64_t)off < DIP(dp)->di_size) {
		off_t chunk = off - off % DIRBLKSIZ;
		if ((err = dir_io(dp, chunk, buf, UIO_READ)) != 0)
			break;
		/* walk to the record at or after off within the chunk */
		int o = 0;
		while (o < DIRBLKSIZ && chunk + o < off) {
			struct direct *ep = (struct direct *)(buf + o);
			if (ep->d_reclen == 0)
				break;
			o += ep->d_reclen;
		}
		for (; o < DIRBLKSIZ;) {
			struct direct *ep = (struct direct *)(buf + o);
			if (ep->d_reclen == 0) {
				o = DIRBLKSIZ;
				break;
			}
			off_t next = chunk + o + ep->d_reclen;
			if (ep->d_ino) {
				struct dirent de;
				size_t rec = DIRENT_RECSIZE(ep->d_namlen);
				if (rec > uio->uio_resid)
					goto out;
				memset(&de, 0, rec);
				de.d_fileno = ep->d_ino;
				de.d_off = next;
				de.d_reclen = rec;
				de.d_type = ep->d_type;
				de.d_namlen = ep->d_namlen;
				memcpy(de.d_name, ep->d_name, ep->d_namlen);
				off_t save = uio->uio_offset;
				if ((err = uiomove(&de, rec, uio)) != 0)
					goto out;
				uio->uio_offset = save;
			}
			o += ep->d_reclen;
			off = next;
			uio->uio_offset = off;
		}
		off = chunk + DIRBLKSIZ;
		uio->uio_offset = off;
	}
	*eofp = 1;
out:
	free(buf, M_TEMP, DIRBLKSIZ);
	return err;
}

static int
ffs_open(struct vnode *vp, int mode, struct proc *p)
{
	if ((mode & FWRITE) && VTOI(vp)->i_ump->um_ronly)
		return EROFS;
	return 0;
}

static int
ffs_close(struct vnode *vp, int fflag, struct proc *p)
{
	return 0;
}

static int
ffs_poll(struct vnode *vp, int events, struct proc *p)
{
	return events & (POLLIN | POLLOUT | POLLRDNORM | POLLWRNORM);
}

static int
ffs_fsync(struct vnode *vp)
{
	struct inode *ip = VTOI(vp);
	if (ip->i_ump->um_j != NULL) {
		ffs_commit(ip->i_ump);
		return 0;
	}
	int err = ffs_iupdate(ip), e = bflush_fsync(ip->i_ump->um_dev);

	return err ? err : e;
}

/*
 * Shutdown: free files that were removed while still open (a running
 * binary replaced by an upgrade, say).  Their last close never comes, and
 * a file system marked clean with them on it would leak their inodes and
 * blocks for good.  The in-core inode stays (it is still referenced and
 * the machine is about to reset); di_mode = 0 keeps ffs_inactive away.
 */
int
ffs_reap_unlinked(struct ffsmount *ump)
{
	struct mutex *m = &ump->um_mount->mnt_vmtx;
	struct inode *ip;
	int n = 0;

	/* exclusive mount lock held; the list also changes under mnt_vmtx */
again:
	mtx_enter(m);
	TAILQ_FOREACH(ip, &ump->um_inodes, i_list) {
		struct vnode *vp = ip->i_vnode;
		mode_t mode = DIP(ip)->di_mode;

		if (DIP(ip)->di_nlink > 0 || mode == 0)
			continue;
		vp->v_holdcnt++;
		mtx_leave(m);
		if (vp->v_type == VREG || vp->v_type == VDIR ||
		    vp->v_type == VLNK)
			ffs_truncate(ip, 0);
		DIP(ip)->di_mode = 0;
		DIP(ip)->di_size = 0;
		ip->i_flag |= IN_MODIFIED;
		ffs_iupdate(ip);
		ffs_ifree(ump, ip->i_number, mode);
		n++;
		vinact_done(vp);	/* the hold */
		goto again;		/* di_mode 0: not picked again */
	}
	mtx_leave(m);
	return n;
}

/*
 * Unused inodes stay in core as a cache, at most this many per mount
 * (1/64 of RAM's pages, ~8k inodes per 2 GiB); beyond it those that
 * nobody has looked up for long are dropped.  Without a cap every inode
 * ever looked up stayed until unmount: a find(1) over /home grew the
 * kernel by a vnode and an inode per file, for good.
 */
u_int
ffs_icache_max(void)
{
	extern int physmem;

	return MAX(physmem / 64, 256);
}

/* can ip be freed without losing anything?  (under mnt_vmtx) */
static int
ffs_idle(struct inode *ip)
{
	struct vnode *vp = ip->i_vnode;

	return vp->v_usecount == 0 && vp->v_holdcnt == 0 &&
	    !(ip->i_flag & IN_MODIFIED) &&
	    vp->v_fifoinfo == NULL && vp->v_socket == NULL &&
	    vp->v_mountedhere == NULL && LIST_EMPTY(&vp->v_advlocks) &&
	    klist_empty(&vp->v_klist);
}

/*
 * Drop unused clean inodes from the front of the list while the mount
 * has too many.  Their contents are in the buffer cache or on disk, so
 * ffs_iget reads them back.  Under mnt_vmtx, where ffs_iget takes its
 * references: nobody can take one meanwhile.  One that was looked up since
 * goes to the back once more: moving it at each use instead would touch
 * its cold neighbours every time.  Looks at a bounded number of entries
 * per call.
 */
static void
ffs_icache_trim(struct ffsmount *ump)
{
	MUTEX_ASSERT_LOCKED(&ump->um_mount->mnt_vmtx);
	struct inode *ip, *nip;
	u_int max = ffs_icache_max(), look = 64;

	for (ip = TAILQ_FIRST(&ump->um_inodes); ip != NULL &&
	    ump->um_ninodes > max && look > 0; ip = nip, look--) {
		nip = TAILQ_NEXT(ip, i_list);
		if (ip->i_recent || !ffs_idle(ip) ||
		    ip->i_vnode == ump->um_mount->mnt_root) {
			ip->i_recent = 0;
			TAILQ_REMOVE(&ump->um_inodes, ip, i_list);
			TAILQ_INSERT_TAIL(&ump->um_inodes, ip, i_list);
			continue;
		}
		TAILQ_REMOVE(&ump->um_inodes, ip, i_list);
		LIST_REMOVE(ip, i_hash);
		ump->um_ninodes--;
		free(ip->i_vnode, M_DEVBUF, sizeof(struct vnode));
		free(ip, M_DEVBUF, sizeof(*ip));
	}
}

/* removed and not in use any more: its blocks and inode go */
#define FFS_DOOMED(ip)	(DIP(ip)->di_nlink <= 0 && !(ip)->i_ump->um_ronly && \
			 DIP(ip)->di_mode != 0)

/*
 * Last reference (vrele): free unlinked inodes, keep others cached.
 * Called pinned (v_holdcnt) and without the mount lock; takes it
 * exclusively only to write the inode or free it.  A lookup can take
 * the vnode again meanwhile, and its last vrele calls this again (with
 * its own pin): only the last pin holder of an unreferenced inode frees
 * it.
 */
static void
ffs_inactive(struct vnode *vp)
{
	struct inode *ip = VTOI(vp);
	struct ffsmount *ump = ip->i_ump;
	struct mount *mp = ump->um_mount;
	struct proc *p = curproc;
	int locked = 0;

again:
	if (!locked && (FFS_DOOMED(ip) || (ip->i_flag & IN_MODIFIED))) {
		srw_enter(&mp->mnt_lock);
		p->p_fsdepth++;
		locked = 1;
	}
	if (locked && FFS_DOOMED(ip)) {
		mode_t mode = DIP(ip)->di_mode;

		mtx_enter(&mp->mnt_vmtx);
		if (vp->v_usecount != 0 || vp->v_holdcnt != 1) {
			/* in use again, or another inactive will see to it */
			vp->v_holdcnt--;
			mtx_leave(&mp->mnt_vmtx);
			goto out;
		}
		/*
		 * Off the in-core list before anything that can sleep, so
		 * ffs_iget never hands out a reference to an inode that is
		 * being freed.
		 */
		TAILQ_REMOVE(&ump->um_inodes, ip, i_list);
		ump->um_ninodes--;
		LIST_REMOVE(ip, i_hash);
		mtx_leave(&mp->mnt_vmtx);
		if (vp->v_type == VREG || vp->v_type == VDIR ||
		    vp->v_type == VLNK)
			ffs_truncate(ip, 0);
		DIP(ip)->di_mode = 0;
		DIP(ip)->di_size = 0;
		ip->i_flag |= IN_MODIFIED;
		ffs_iupdate(ip);
		ffs_ifree(ump, ip->i_number, mode);
		free(vp, M_DEVBUF, sizeof(*vp));
		free(ip, M_DEVBUF, sizeof(*ip));
		goto out;
	}
	if (locked)
		ffs_iupdate(ip);	/* may sleep: someone may take it again */
	mtx_enter(&mp->mnt_vmtx);
	if (vp->v_usecount == 0 && vp->v_holdcnt == 1 && FFS_DOOMED(ip)) {
		/* removed while we were at it, and we are the last pin */
		mtx_leave(&mp->mnt_vmtx);
		goto again;
	}
	vp->v_holdcnt--;
	if (vp->v_usecount == 0)
		ffs_icache_trim(ump);
	mtx_leave(&mp->mnt_vmtx);
out:
	if (locked) {
		if (mp->mnt_jcheck != NULL && p->p_fsdepth == 1)
			mp->mnt_jcheck(mp);
		p->p_fsdepth--;
		srw_exit(&mp->mnt_lock);
	}
}

/*
 * vrele, under mnt_vmtx: would ffs_inactive do nothing but keep it?  Who
 * changes the inode later has a reference of their own.
 */
static int
ffs_keep(struct vnode *vp)
{
	struct inode *ip = VTOI(vp);

	return !(ip->i_flag & IN_MODIFIED) && !FFS_DOOMED(ip) &&
	    ip->i_ump->um_ninodes <= ffs_icache_max();
}

const struct vops ffs_vops = {
	.vop_lookup = ffs_lookup,
	.vop_create = ffs_create,
	.vop_remove = ffs_remove,
	.vop_rmdir = ffs_rmdir,
	.vop_link = ffs_link,
	.vop_rename = ffs_rename,
	.vop_symlink = ffs_symlink,
	.vop_readlink = ffs_readlink,
	.vop_read = ffs_read,
	.vop_write = ffs_write,
	.vop_getattr = ffs_getattr,
	.vop_setattr = ffs_setattr,
	.vop_readdir = ffs_readdir,
	.vop_open = ffs_open,
	.vop_close = ffs_close,
	.vop_poll = ffs_poll,
	.vop_fsync = ffs_fsync,
	.vop_inactive = ffs_inactive,
	.vop_keep = ffs_keep,
	.vop_bmap = ffs_vbmap,
	.vop_getpages = ffs_getpages,
};

/* device nodes on FFS: device I/O, FFS attributes */
extern const struct vops spec_vops;
struct vops ffs_specops;

void
ffs_specops_init(void)
{
	ffs_specops = spec_vops;
	ffs_specops.vop_getattr = ffs_getattr;
	ffs_specops.vop_setattr = ffs_setattr;
	ffs_specops.vop_inactive = ffs_inactive;
}
