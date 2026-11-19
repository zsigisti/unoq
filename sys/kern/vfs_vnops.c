/* Vnode-backed open files. */
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/file.h>
#include <sys/vnode.h>
#include <sys/conf.h>
#include <sys/uio.h>
#include <sys/stat.h>
#include <sys/fcntl.h>
#include <sys/filio.h>
#include <sys/poll.h>
#include <sys/unistd.h>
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
	return VOP(vp, write)(vp, uio, ioflag);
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
		return ENOTTY;
	case VCHR:
	case VBLK:
		return VOP(vp, ioctl)(vp, cmd, data, fp->f_flag, p);
	case VFIFO:			/* wave1-ipc */
		return fifo_ioctl(vp, cmd, data);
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
		vp->v_writecount--;
	if (vp->v_type == VFIFO)	/* wave1-ipc */
		err = fifo_close(vp, fp->f_flag, p);
	else if (VOP(vp, close))
		err = VOP(vp, close)(vp, fp->f_flag, p);
	vrele(vp);
	return err;
}

const struct fileops vnops = {
	vn_read, vn_write, vn_ioctl, vn_poll, vn_fstat, vn_closefile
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
	int err;

	if (fmode & O_CREAT) {
		ndinit(&nd, CREATE, (fmode & O_NOFOLLOW) ? 0 : FOLLOW, p, dirfd,
		    path);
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
				return err;
			}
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
	if ((fmode & O_TRUNC) && vp->v_type == VREG) {
		memset(&va, 0xff, sizeof(va));
		va.va_size = 0;
		va.va_atime.tv_nsec = va.va_mtime.tv_nsec = VNOVAL;
		if ((err = VOP(vp, setattr)(vp, &va)) != 0)
			goto bad;
	}
	if (vp->v_type == VFIFO) {	/* wave1-ipc */
		if ((err = fifo_open(vp, fmode, p)) != 0)
			goto bad;
	} else if (vp->v_type == VCHR && spec_isclone(vp)) {
		struct vnode *cvp;	/* the open gets its own vnode */
		if ((err = spec_open_clone(vp, fmode, p, &cvp)) != 0)
			goto bad;
		vrele(vp);
		vp = cvp;
	} else if (VOP(vp, open) && (err = VOP(vp, open)(vp, fmode, p)) != 0)
		goto bad;
	if (fmode & FWRITE)
		vp->v_writecount++;
	*vpp = vp;
	return 0;
bad:
	vrele(vp);
	return err;
}
