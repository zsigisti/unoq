/* Vnode-backed open files. */
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/pledge.h>
#include <sys/file.h>
#include <sys/vnode.h>
#include <sys/conf.h>
#include <sys/uio.h>
#include <sys/stat.h>
#include <sys/fcntl.h>
#include <sys/filio.h>
#include <sys/poll.h>
#include <sys/rwlock.h>
#include <sys/unistd.h>
#include <sys/fstrim.h>
#include <machine/cpu.h>

static int
vn_read(struct file *fp, struct uio *uio, int flags)
{
	struct vnode *vp = fp->f_data;
	int ioflag = (fp->f_flag & FNONBLOCK) ? IO_NDELAY : 0;

	if (vp->v_type == VDIR)
		return EISDIR;
	if (vp->v_type == VFIFO)	/* wave1-ipc */
		return fifo_read(vp, uio, ioflag);
	return VOP(vp, read)(vp, uio, ioflag);
}

static int
vn_write(struct file *fp, struct uio *uio, int flags)
{
	struct vnode *vp = fp->f_data;
	int ioflag = 0;

	if (fp->f_flag & FNONBLOCK)
		ioflag |= IO_NDELAY;
	if ((fp->f_flag & O_APPEND) && vp->v_type == VREG)
		ioflag |= IO_APPEND;
	if (fp->f_flag & O_SYNC)
		ioflag |= IO_SYNC;
	if (vp->v_type == VFIFO)	/* wave1-ipc */
		return fifo_write(vp, uio, ioflag);
	if (klist_empty(&vp->v_klist))
		return VOP(vp, write)(vp, uio, ioflag);
	/* kqueue watchers: NOTE_WRITE, and NOTE_EXTEND if the file grew */
	struct vattr va;
	off_t before = VOP(vp, getattr)(vp, &va) == 0 ? va.va_size : -1;
	ssize_t resid = uio->uio_resid;
	int err = VOP(vp, write)(vp, uio, ioflag);
	if (uio->uio_resid != resid) {
		long hint = NOTE_WRITE;
		if (VOP(vp, getattr)(vp, &va) == 0 && va.va_size > before)
			hint |= NOTE_EXTEND;
		VN_KNOTE(vp, hint);
	}
	return err;
}

static int
vn_ioctl(struct file *fp, u_long cmd, void *data, struct proc *p)
{
	struct vnode *vp = fp->f_data;
	struct vattr va;
	int err;

	switch (vp->v_type) {
	case VREG:
	case VDIR:
		if (cmd == FIONREAD) {
			if ((err = VOP(vp, getattr)(vp, &va)) != 0)
				return err;
			*(int *)data = (int)(va.va_size - fp->f_offset);
			return 0;
		}
		if (cmd == FIONBIO || cmd == FIOASYNC)
			return 0;
		if (cmd == FIOFSTRIM) {
			if ((err = suser(p)) != 0)
				return err;
			return vfs_trim_mount(vp->v_mount, data);
		}
		return ENOTTY;
	case VCHR:
	case VBLK:
		return VOP(vp, ioctl)(vp, cmd, data, fp->f_flag, p);
	case VFIFO:			/* wave1-ipc */
		return fifo_ioctl(vp, cmd, data, fp->f_flag);
	default:
		return ENOTTY;
	}
}

static int
vn_poll(struct file *fp, int events, struct proc *p)
{
	struct vnode *vp = fp->f_data;
	if (vp->v_type == VFIFO)	/* wave1-ipc */
		return fifo_poll(vp, fp->f_flag, events, p);
	if (VOP(vp, poll))
		return VOP(vp, poll)(vp, events, p);
	return events & (POLLIN | POLLOUT | POLLRDNORM | POLLWRNORM);
}

static int
vn_fstat(struct file *fp, struct stat *sb, struct proc *p)
{
	return vn_stat(fp->f_data, sb);
}

static int
vn_closefile(struct file *fp, struct proc *p)
{
	struct vnode *vp = fp->f_data;
	int err = 0;

	if (fp->f_flag & FWRITE)
		vn_write_put(vp);
	if (vp->v_type == VFIFO)	/* wave1-ipc */
		err = fifo_close(vp, fp->f_flag, p);
	else if (VOP(vp, close))
		err = VOP(vp, close)(vp, fp->f_flag, p);
	vrele(vp);
	return err;
}

/*
 * kqueue on vnodes.  Regular files and directories: EVFILT_READ reports
 * the bytes left from the file offset, EVFILT_WRITE is always ready,
 * EVFILT_VNODE collects the NOTE_* hints the VFS layer posts with
 * VN_KNOTE (vfs_syscalls.c, vn_write).  FIFOs and devices have their own.
 */
static void
filt_vndetach(struct knote *kn)
{
	struct vnode *vp = kn->kn_fp->f_data;

	klist_remove(&vp->v_klist, kn);
}

/*
 * The file's size comes from getattr, which takes the mount lock: never
 * under the klist lock.  f_modify/f_process fetch it first and leave it
 * in kn_hook; a posted change (hint) only activates the knote, and the
 * kevent that collects it computes the bytes left with a fresh size.
 */
#define KN_VSIZE(kn)	((off_t)(intptr_t)(kn)->kn_hook)

static void
filt_vnsize(struct knote *kn)
{
	struct vnode *vp = kn->kn_fp->f_data;
	struct vattr va;

	if (VOP(vp, getattr)(vp, &va) == 0)
		kn->kn_hook = (void *)(intptr_t)va.va_size;
}

static int
filt_vnread(struct knote *kn, long hint)
{
	if (hint == NOTE_REVOKE) {
		kn->kn_flags |= (EV_EOF | EV_ONESHOT);
		return 1;
	}
	if (hint != 0)
		return 1;	/* changed: f_process recomputes */
	kn->kn_data = KN_VSIZE(kn) - kn->kn_fp->f_offset;
	if (kn->kn_data == 0 && (kn->kn_sfflags & NOTE_EOF)) {
		kn->kn_fflags |= NOTE_EOF;
		return 1;
	}
	return kn->kn_data != 0;
}

static int
filt_vnwrite(struct knote *kn, long hint)
{
	if (hint == NOTE_REVOKE) {
		kn->kn_flags |= (EV_EOF | EV_ONESHOT);
		return 1;
	}
	kn->kn_data = 0;
	return 1;
}

static int
filt_vnode(struct knote *kn, long hint)
{
	if (kn->kn_sfflags & hint)
		kn->kn_fflags |= hint;
	if (hint == NOTE_REVOKE) {
		kn->kn_flags |= EV_EOF;
		return 1;
	}
	return kn->kn_fflags != 0;
}

/* the knote's klist lock: FIFOs' klists use fifo_lock */
static struct rwlock *
filt_vnlock(struct knote *kn)
{
	struct vnode *vp = kn->kn_fp->f_data;

	return vp->v_type == VFIFO ? &fifo_lock : &vn_klock;
}

static int
filt_vnmodify(struct kevent *kev, struct knote *kn)
{
	struct rwlock *l = filt_vnlock(kn);
	int active;

	if (kn->kn_fop->f_event == filt_vnread)
		filt_vnsize(kn);
	rw_enter_write(l);
	active = knote_modify(kev, kn);
	rw_exit_write(l);
	return active;
}

static int
filt_vnprocess(struct knote *kn, struct kevent *kev)
{
	struct rwlock *l = filt_vnlock(kn);
	int active;

	if (kn->kn_fop->f_event == filt_vnread)
		filt_vnsize(kn);
	rw_enter_write(l);
	active = knote_process(kn, kev);
	rw_exit_write(l);
	return active;
}

static const struct filterops vn_rfiltops = {
	.f_flags = FILTEROP_ISFD | FILTEROP_MPSAFE, .f_detach = filt_vndetach,
	.f_event = filt_vnread,
	.f_modify = filt_vnmodify, .f_process = filt_vnprocess,
};
static const struct filterops vn_wfiltops = {
	.f_flags = FILTEROP_ISFD | FILTEROP_MPSAFE, .f_detach = filt_vndetach,
	.f_event = filt_vnwrite,
	.f_modify = filt_vnmodify, .f_process = filt_vnprocess,
};
static const struct filterops vn_vfiltops = {
	.f_flags = FILTEROP_ISFD | FILTEROP_MPSAFE, .f_detach = filt_vndetach,
	.f_event = filt_vnode,
	.f_modify = filt_vnmodify, .f_process = filt_vnprocess,
};

static int
vn_kqfilter(struct file *fp, struct knote *kn)
{
	struct vnode *vp = fp->f_data;

	if (vp->v_type == VFIFO && kn->kn_filter != EVFILT_VNODE)
		return fifo_kqfilter(vp, fp->f_flag, kn);
	if ((vp->v_type == VCHR || vp->v_type == VBLK) &&
	    kn->kn_filter != EVFILT_VNODE)
		return spec_kqfilter(vp, kn);
	switch (kn->kn_filter) {
	case EVFILT_READ:
		kn->kn_fop = &vn_rfiltops;
		break;
	case EVFILT_WRITE:
		kn->kn_fop = &vn_wfiltops;
		break;
	case EVFILT_VNODE:
		kn->kn_fop = &vn_vfiltops;
		break;
	default:
		return EINVAL;
	}
	klist_insert(&vp->v_klist, kn);
	return 0;
}

const struct fileops vnops = {
	vn_read, vn_write, vn_ioctl, vn_poll, vn_fstat, vn_closefile,
	vn_kqfilter
};

/*
 * Open (and maybe create) a file.  fmode is FREAD/FWRITE|O_* flags.
 * Returns the vnode with a reference in *vpp.
 */
int
vn_open(struct proc *p, int dirfd, const char *path, int fmode, mode_t cmode,
    struct vnode **vpp)
{
	struct nameidata nd;
	struct vnode *vp;
	struct vattr va;
	int err, wheld = 0, want = 0;
	uint64_t promise = 0;

	if (fmode & FREAD)
		promise |= PLEDGE_RPATH, want |= UNVEIL_READ;
	if (fmode & (FWRITE | O_TRUNC))
		promise |= PLEDGE_WPATH, want |= UNVEIL_WRITE;
	if (fmode & O_CREAT)
		promise |= PLEDGE_CPATH, want |= UNVEIL_CREATE;
	if (fmode & FPLEDGEOPEN)
		want |= UNVEIL_PLEDGEOPEN;
	if (fmode & O_CREAT) {
again:
		ndinit(&nd, CREATE, (fmode & O_NOFOLLOW) ? 0 : FOLLOW, p, dirfd,
		    path);
		nd.ni_pledge = promise;
		nd.ni_unveil = want;
		if ((err = namei(&nd)) != 0)
			return err;
		if (nd.ni_vp == NULL) {
			if (nd.ni_flags & TRAILINGSLASH) {
				nddone(&nd);
				return EISDIR;
			}
			if ((err = vn_access(nd.ni_dvp, W_OK, p->p_ucred))) {
				nddone(&nd);
				return err;
			}
			memset(&va, 0xff, sizeof(va));
			va.va_type = VREG;
			va.va_mode = cmode & ~p->p_p->ps_umask & ALLPERMS;
			err = VOP(nd.ni_dvp, create)(nd.ni_dvp, &nd.ni_cnd, &va,
			    &nd.ni_vp);
			if (err) {
				nddone(&nd);
				if (err == ERELOOKUP)	/* created meanwhile */
					goto again;
				return err;
			}
			VN_KNOTE(nd.ni_dvp, NOTE_WRITE);
			fmode &= ~O_TRUNC;
		} else if (fmode & O_EXCL) {
			nddone(&nd);
			return EEXIST;
		}
		vp = nd.ni_vp;
		nd.ni_vp = NULL;
		vrele(nd.ni_dvp);
		nd.ni_dvp = NULL;
	} else {
		ndinit(&nd, LOOKUP, (fmode & O_NOFOLLOW) ? 0 : FOLLOW, p, dirfd,
		    path);
		nd.ni_pledge = promise;
		nd.ni_unveil = want;
		if ((err = namei(&nd)) != 0)
			return err;
		vp = nd.ni_vp;
	}

	if (vp->v_type == VLNK) {
		err = ELOOP;
		goto bad;
	}
	if ((fmode & O_DIRECTORY) && vp->v_type != VDIR) {
		err = ENOTDIR;
		goto bad;
	}
	if (vp->v_type == VSOCK) {
		err = EOPNOTSUPP;
		goto bad;
	}
	if ((fmode & FWRITE) && vp->v_type == VDIR) {
		err = EISDIR;
		goto bad;
	}
	if ((fmode & FREAD) &&
	    (err = vn_access(vp, R_OK, p->p_ucred)) != 0)
		goto bad;
	if ((fmode & (FWRITE | O_TRUNC)) &&
	    (err = vn_access(vp, W_OK, p->p_ucred)) != 0)
		goto bad;
	/*
	 * A running program's file (pages of it are read back on demand):
	 * the write count is taken now, so no exec can start meanwhile.
	 */
	if ((fmode & (FWRITE | O_TRUNC)) && (err = vn_write_get(vp)) != 0)
		goto bad;
	wheld = (fmode & (FWRITE | O_TRUNC)) != 0;
	if ((fmode & O_TRUNC) && vp->v_type == VREG) {
		memset(&va, 0xff, sizeof(va));
		va.va_size = 0;
		va.va_atime.tv_nsec = va.va_mtime.tv_nsec = VNOVAL;
		if ((err = VOP(vp, setattr)(vp, &va)) != 0)
			goto bad;
		VN_KNOTE(vp, NOTE_ATTRIB | NOTE_TRUNCATE | NOTE_WRITE);
	}
	if (vp->v_type == VFIFO) {	/* wave1-ipc */
		if ((err = fifo_open(vp, fmode, p)) != 0)
			goto bad;
	} else if (vp->v_type == VCHR && spec_isclone(vp)) {
		struct vnode *cvp;	/* the open gets its own vnode */
		if ((err = spec_open_clone(vp, fmode, p, &cvp)) != 0)
			goto bad;
		if (wheld) {	/* the count moves to the clone */
			vn_write_put(vp);
			wheld = vn_write_get(cvp) == 0;
		}
		vrele(vp);
		vp = cvp;
	} else if (VOP(vp, open) && (err = VOP(vp, open)(vp, fmode, p)) != 0)
		goto bad;
	if (wheld && !(fmode & FWRITE))
		vn_write_put(vp);	/* truncate only: checked, not kept */
	*vpp = vp;
	return 0;
bad:
	if (wheld)
		vn_write_put(vp);
	vrele(vp);
	return err;
}
