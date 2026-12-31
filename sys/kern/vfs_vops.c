/*
 * VOP wrappers: every vnode operation goes through here (the VOP()
 * macro), and takes the vnode's mount lock around the file system's
 * own function.  See the locking comment in sys/vnode.h.
 *
 *  shared:     lookup readlink read getattr readdir open close bmap getpages
 *  exclusive:  create remove rmdir link rename symlink write setattr
 *              fsync, and the mount's sync
 *  none:       device and FIFO I/O on special files (read write ioctl
 *              poll open close: a tty read can wait for hours), poll on
 *              files (it only reports "ready"), and vop_inactive, which
 *              the file system locks itself (vrele, vfs_subr.c)
 *
 * A write from user space is copied into the kernel before the lock is
 * taken: a page fault under an exclusive hold could wait for a file
 * system whose holder waits for this one.
 *
 * namei() runs under the shared lock, so by the time a name-changing
 * operation holds it exclusive, what it looked up may have moved: two
 * open(O_CREAT)s of one new name both found nothing, or the file to
 * remove was renamed.  Those wrappers look the names up again under the
 * exclusive lock and return ERELOOKUP when anything changed; the
 * syscall dispatcher then runs the whole syscall again (nothing was
 * done yet).
 */
#include <sys/systm.h>
#include <sys/malloc.h>
#include <sys/proc.h>
#include <sys/vnode.h>
#include <sys/uio.h>
#include <machine/cpu.h>
#include <uvm/uvm_vnode.h>

#define LK_SH	0
#define LK_EX	1

/* special files: device and FIFO I/O does not touch the file system */
#define VSPECIAL(vp)	((vp)->v_type == VCHR || (vp)->v_type == VBLK || \
			 (vp)->v_type == VFIFO || (vp)->v_type == VSOCK)

static struct mount *
fs_lock(struct vnode *vp, int mode)
{
	struct mount *mp = vp->v_mount;
	struct proc *p = curproc;

	if (mp == NULL)
		return NULL;
	if (mode == LK_EX)
		srw_enter(&mp->mnt_lock);
	else if (p->p_faultio)
		srw_enter_shared_nowq(&mp->mnt_lock);
	else
		srw_enter_shared(&mp->mnt_lock);
	p->p_fsdepth++;
	return mp;
}

static void
fs_unlock(struct mount *mp)
{
	if (mp == NULL)
		return;
	if (mp->mnt_jcheck != NULL && curproc->p_fsdepth == 1 &&
	    srw_held_excl(&mp->mnt_lock))
		mp->mnt_jcheck(mp);
	curproc->p_fsdepth--;
	srw_exit(&mp->mnt_lock);
}

int
vfs_fslocked(void)
{
	return curproc->p_fsdepth > 0;
}

/*
 * Under the exclusive lock: is cn in dvp still want (NULL: absent)?
 * 0 if so, ERELOOKUP if not, or the lookup's own error.
 */
static int
name_is(struct vnode *dvp, struct componentname *cn, struct vnode *want)
{
	struct vnode *vp = NULL;
	int err;

	err = dvp->v_op->vop_lookup(dvp, cn, &vp);
	if (err == ENOENT)
		vp = NULL;
	else if (err)
		return err;
	if (vp != NULL)
		vrele(vp);	/* deferred: we hold the mount lock */
	return vp == want ? 0 : ERELOOKUP;
}

int
vopw_lookup(struct vnode *dvp, struct componentname *cn, struct vnode **vpp)
{
	struct mount *mp = fs_lock(dvp, LK_SH);
	int err = dvp->v_op->vop_lookup(dvp, cn, vpp);

	fs_unlock(mp);
	return err;
}

int
vopw_create(struct vnode *dvp, struct componentname *cn, struct vattr *va,
    struct vnode **vpp)
{
	struct mount *mp = fs_lock(dvp, LK_EX);
	int err = name_is(dvp, cn, NULL);

	if (err == 0)
		err = dvp->v_op->vop_create(dvp, cn, va, vpp);
	fs_unlock(mp);
	return err;
}

int
vopw_remove(struct vnode *dvp, struct componentname *cn, struct vnode *vp)
{
	struct mount *mp = fs_lock(dvp, LK_EX);
	int err = name_is(dvp, cn, vp);

	if (err == 0)
		err = dvp->v_op->vop_remove(dvp, cn, vp);

	fs_unlock(mp);
	return err;
}

int
vopw_rmdir(struct vnode *dvp, struct componentname *cn, struct vnode *vp)
{
	struct mount *mp = fs_lock(dvp, LK_EX);
	int err = name_is(dvp, cn, vp);

	if (err == 0)
		err = dvp->v_op->vop_rmdir(dvp, cn, vp);

	fs_unlock(mp);
	return err;
}

int
vopw_link(struct vnode *dvp, struct componentname *cn, struct vnode *vp)
{
	struct mount *mp;
	int err;

	if (vp->v_mount != dvp->v_mount)
		return EXDEV;
	mp = fs_lock(dvp, LK_EX);
	err = name_is(dvp, cn, NULL);
	if (err == 0) {
		struct vattr va;

		/* not unlinked meanwhile (a link would bring it back) */
		if ((err = vp->v_op->vop_getattr(vp, &va)) == 0 &&
		    va.va_nlink == 0)
			err = ENOENT;
	}
	if (err == 0)
		err = dvp->v_op->vop_link(dvp, cn, vp);
	fs_unlock(mp);
	return err;
}

int
vopw_rename(struct vnode *fdvp, struct componentname *fcn, struct vnode *fvp,
    struct vnode *tdvp, struct componentname *tcn, struct vnode *tvp)
{
	struct mount *mp;
	int err;

	if (fdvp->v_mount != tdvp->v_mount ||
	    (fvp && fvp->v_mount != fdvp->v_mount) ||
	    (tvp && tvp->v_mount != tdvp->v_mount))
		return EXDEV;
	mp = fs_lock(fdvp, LK_EX);
	err = name_is(fdvp, fcn, fvp);
	if (err == 0)
		err = name_is(tdvp, tcn, tvp);
	if (err == 0)
		err = fdvp->v_op->vop_rename(fdvp, fcn, fvp, tdvp, tcn, tvp);
	fs_unlock(mp);
	return err;
}

int
vopw_symlink(struct vnode *dvp, struct componentname *cn, struct vattr *va,
    const char *target, struct vnode **vpp)
{
	struct mount *mp = fs_lock(dvp, LK_EX);
	int err = name_is(dvp, cn, NULL);

	if (err == 0)
		err = dvp->v_op->vop_symlink(dvp, cn, va, target, vpp);

	fs_unlock(mp);
	return err;
}

int
vopw_readlink(struct vnode *vp, struct uio *uio)
{
	struct mount *mp = fs_lock(vp, LK_SH);
	int err = vp->v_op->vop_readlink(vp, uio);

	fs_unlock(mp);
	return err;
}

int
vopw_read(struct vnode *vp, struct uio *uio, int ioflag)
{
	struct mount *mp;
	int err;

	if (VSPECIAL(vp))
		return vp->v_op->vop_read(vp, uio, ioflag);
	mp = fs_lock(vp, LK_SH);
	err = vp->v_uvn != NULL ? uvn_read(vp, uio, ioflag) :
	    vp->v_op->vop_read(vp, uio, ioflag);
	fs_unlock(mp);
	return err;
}

/* the next n bytes of a user uio, without moving it */
static int
uio_peek(struct uio *uio, void *buf, size_t n)
{
	struct iovec *iov = uio->uio_iov;
	char *d = buf;
	int err;

	for (int i = 0; n > 0 && i < uio->uio_iovcnt; i++, iov++) {
		size_t c = MIN(iov->iov_len, n);

		if (c == 0)
			continue;
		if ((err = copyin(iov->iov_base, d, c)) != 0)
			return err;
		d += c;
		n -= c;
	}
	return 0;
}

/* move a uio past n bytes that were used */
static void
uio_skip(struct uio *uio, size_t n)
{
	while (n > 0 && uio->uio_iovcnt > 0) {
		struct iovec *iov = uio->uio_iov;
		size_t c = MIN(iov->iov_len, n);

		iov->iov_base = (char *)iov->iov_base + c;
		iov->iov_len -= c;
		uio->uio_resid -= c;
		uio->uio_offset += c;
		n -= c;
		if (iov->iov_len == 0) {
			uio->uio_iov++;
			uio->uio_iovcnt--;
		}
	}
}

/*
 * A write from user space, through a kernel buffer of at most this much
 * per lock hold.  A bigger write is several holds: another thread can
 * see it half done, and two O_APPEND writers can interleave by chunk.
 */
#define WB_MAX		(256 * 1024)
#define WB_STACK	512

int
vopw_write(struct vnode *vp, struct uio *uio, int ioflag)
{
	char sbuf[WB_STACK], *buf;
	size_t bsz;
	struct mount *mp;
	int err = 0;

	if (VSPECIAL(vp))
		return vp->v_op->vop_write(vp, uio, ioflag);
	if (uio->uio_segflg != UIO_USERSPACE || vp->v_mount == NULL) {
		size_t resid = uio->uio_resid, done;

		mp = fs_lock(vp, LK_EX);
		err = vp->v_op->vop_write(vp, uio, ioflag);
		done = resid - uio->uio_resid;
		if (vp->v_uvn != NULL)
			uvn_wrote(vp, uio->uio_offset - done, done);
		fs_unlock(mp);
		return err;
	}
	bsz = MIN(uio->uio_resid, WB_MAX);
	buf = bsz <= WB_STACK ? sbuf : malloc(bsz, M_TEMP, M_WAITOK);
	while (uio->uio_resid > 0) {
		size_t n = MIN(uio->uio_resid, bsz), done;
		struct iovec kiov;
		struct uio k;

		if ((err = uio_peek(uio, buf, n)) != 0)
			break;
		kiov.iov_base = buf;
		kiov.iov_len = n;
		k.uio_iov = &kiov;
		k.uio_iovcnt = 1;
		k.uio_offset = uio->uio_offset;
		k.uio_resid = n;
		k.uio_segflg = UIO_SYSSPACE;
		k.uio_rw = UIO_WRITE;
		k.uio_procp = uio->uio_procp;
		mp = fs_lock(vp, LK_EX);
		err = vp->v_op->vop_write(vp, &k, ioflag);
		done = n - k.uio_resid;
		if (vp->v_uvn != NULL)
			uvn_wrote(vp, k.uio_offset - done, done);
		fs_unlock(mp);
		uio_skip(uio, done);
		uio->uio_offset = k.uio_offset;	/* O_APPEND moved it */
		if (err || k.uio_resid)
			break;
	}
	if (buf != sbuf)
		free(buf, M_TEMP, bsz);
	return err;
}

int
vopw_getattr(struct vnode *vp, struct vattr *va)
{
	struct mount *mp = fs_lock(vp, LK_SH);
	int err = vp->v_op->vop_getattr(vp, va);

	fs_unlock(mp);
	return err;
}

int
vopw_setattr(struct vnode *vp, struct vattr *va)
{
	struct mount *mp = fs_lock(vp, LK_EX);
	int err = vp->v_op->vop_setattr(vp, va);

	if (err == 0 && va->va_size != VNOVAL && vp->v_uvn != NULL)
		uvn_truncated(vp, va->va_size);
	fs_unlock(mp);
	return err;
}

int
vopw_readdir(struct vnode *vp, struct uio *uio, int *eofp)
{
	struct mount *mp = fs_lock(vp, LK_SH);
	int err = vp->v_op->vop_readdir(vp, uio, eofp);

	fs_unlock(mp);
	return err;
}

int
vopw_open(struct vnode *vp, int mode, struct proc *p)
{
	struct mount *mp;
	int err;

	if (VSPECIAL(vp))
		return vp->v_op->vop_open(vp, mode, p);
	mp = fs_lock(vp, LK_SH);
	err = vp->v_op->vop_open(vp, mode, p);
	fs_unlock(mp);
	return err;
}

int
vopw_close(struct vnode *vp, int fflag, struct proc *p)
{
	struct mount *mp;
	int err;

	if (VSPECIAL(vp))
		return vp->v_op->vop_close(vp, fflag, p);
	mp = fs_lock(vp, LK_SH);
	err = vp->v_op->vop_close(vp, fflag, p);
	fs_unlock(mp);
	return err;
}

int
vopw_ioctl(struct vnode *vp, u_long cmd, void *data, int fflag,
    struct proc *p)
{
	struct mount *mp;
	int err;

	if (VSPECIAL(vp))
		return vp->v_op->vop_ioctl(vp, cmd, data, fflag, p);
	mp = fs_lock(vp, LK_SH);
	err = vp->v_op->vop_ioctl(vp, cmd, data, fflag, p);
	fs_unlock(mp);
	return err;
}

int
vopw_poll(struct vnode *vp, int events, struct proc *p)
{
	return vp->v_op->vop_poll(vp, events, p);
}

int
vopw_fsync(struct vnode *vp)
{
	char *buf = vp->v_uvn != NULL ?
	    malloc(PAGE_SIZE, M_TEMP, M_WAITOK) : NULL;
	struct mount *mp = fs_lock(vp, LK_EX);
	int err = 0, err2;

	if (buf != NULL)
		err = uvn_flush(vp, 0, INT64_MAX, buf);
	err2 = vp->v_op->vop_fsync(vp);
	fs_unlock(mp);
	if (buf != NULL)
		free(buf, M_TEMP, PAGE_SIZE);
	return err ? err : err2;
}

/* What was changed through shared mappings goes to the file. */
int
vopw_flushpages(struct vnode *vp, off_t from, off_t to, char *buf)
{
	struct mount *mp = fs_lock(vp, LK_EX);
	struct vattr va;
	int err;

	/* a removed file only the pages themselves refer to: no use */
	if (__atomic_load_n(&vp->v_usecount, __ATOMIC_ACQUIRE) == 1 &&
	    vp->v_op->vop_getattr(vp, &va) == 0 && va.va_nlink == 0)
		err = ENOENT;
	else
		err = uvn_flush(vp, from, to, buf);
	fs_unlock(mp);
	return err;
}

int
vopw_pagein(struct vnode *vp, off_t off, int n, paddr_t pa)
{
	struct mount *mp;
	int err;

	curproc->p_faultio++;
	mp = fs_lock(vp, LK_SH);
	err = uvn_fill(vp, off, n, pa);
	fs_unlock(mp);
	curproc->p_faultio--;
	return err;
}

int
vopw_bmap(struct vnode *vp, off_t off, dev_t *devp, daddr_t *blknop,
    size_t *contigp)
{
	struct mount *mp = fs_lock(vp, LK_SH);
	int err = vp->v_op->vop_bmap(vp, off, devp, blknop, contigp);

	fs_unlock(mp);
	return err;
}

int
vopw_getpages(struct vnode *vp, off_t off, int n, paddr_t *pa)
{
	struct mount *mp = fs_lock(vp, LK_SH);
	/* changed through a mapping: only a read sees that (uvn_read) */
	int got = uvn_changed(vp) ? 0 : vp->v_op->vop_getpages(vp, off, n, pa);

	fs_unlock(mp);
	return got;
}

int
vfs_sync_mount(struct mount *mp)
{
	int err;

	if (mp->mnt_sync == NULL)
		return 0;
	srw_enter(&mp->mnt_lock);
	curproc->p_fsdepth++;
	err = mp->mnt_sync(mp);
	curproc->p_fsdepth--;
	srw_exit(&mp->mnt_lock);
	return err;
}

void
vfs_commit_journals(void)
{
	struct mount *mp;

	srw_enter_shared(&vfs_mountlock);
	TAILQ_FOREACH(mp, &mountlist, mnt_list)
		if (mp->mnt_jpending != NULL && mp->mnt_jpending(mp))
			vfs_sync_mount(mp);
	srw_exit(&vfs_mountlock);
}

int
vfs_trim_mount(struct mount *mp, struct fs_trim *t)
{
	int err;

	if (mp == NULL || mp->mnt_trim == NULL)
		return EOPNOTSUPP;
	srw_enter(&mp->mnt_lock);
	curproc->p_fsdepth++;
	err = mp->mnt_trim(mp, t);
	curproc->p_fsdepth--;
	srw_exit(&mp->mnt_lock);
	return err;
}

int
vfs_statfs_mount(struct mount *mp, void *sf)
{
	int err;

	if (mp->mnt_statfs == NULL)
		return EOPNOTSUPP;
	srw_enter_shared(&mp->mnt_lock);
	curproc->p_fsdepth++;
	err = mp->mnt_statfs(mp, sf);
	curproc->p_fsdepth--;
	srw_exit(&mp->mnt_lock);
	return err;
}
