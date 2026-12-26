/* File system system calls (OpenBSD ABI). */
#include <sys/systm.h>
#include <sys/malloc.h>
#include <sys/proc.h>
#include <sys/pledge.h>
#include <sys/file.h>
#include <sys/filedesc.h>
#include <sys/vnode.h>
#include <uvm/uvm_vnode.h>
#include <sys/conf.h>
#include <sys/uio.h>
#include <sys/stat.h>
#include <sys/fcntl.h>
#include <sys/unistd.h>
#include <sys/dirent.h>
#include <sys/resource.h>
#include <machine/cpu.h>

/* kqueue: the EVFILT_VNODE hint for a successful setattr */
static long
setattr_hint(const struct vattr *va)
{
	long hint = NOTE_ATTRIB;

	if (va->va_size != (off_t)VNOVAL)
		hint |= NOTE_TRUNCATE | NOTE_WRITE;
	return hint;
}

#define SYSARGS	struct proc *p, uint64_t *args, register_t *retval
#define UPATH(i, buf) do { int _e = copyinstr((const void *)args[i], buf, \
	MAXPATHLEN, NULL); if (_e) return _e; } while (0)

int vn_open(struct proc *, int, const char *, int, mode_t, struct vnode **);

static char *
pathbuf(void)
{
	return malloc(MAXPATHLEN, M_TEMP, M_WAITOK);
}

static void
pathfree(char *b)
{
	free(b, M_TEMP, MAXPATHLEN);
}

/* the vnode file at fd, held (FRELE) */
static int
getvnode(struct proc *p, int fd, struct file **fpp)
{
	struct file *fp = fd_getfile(p->p_fd, fd);

	if (fp == NULL)
		return EBADF;
	if (fp->f_type != DTYPE_VNODE) {
		FRELE(fp, p);
		return EINVAL;
	}
	*fpp = fp;
	return 0;
}

static int
do_open(struct proc *p, int dirfd, const char *upath, int oflags, mode_t mode,
    register_t *retval, int extra)
{
	char *path = pathbuf();
	struct vnode *vp;
	struct file *fp;
	int fd, err, fflags;

	if ((err = copyinstr(upath, path, MAXPATHLEN, NULL)) != 0)
		goto out;
	if ((oflags & O_ACCMODE) == O_ACCMODE) {
		err = EINVAL;
		goto out;
	}
	fflags = FFLAGS(oflags);
	/*
	 * The slot is reserved first (a larval file nobody else sees), as
	 * OpenBSD does: no file gets created when the table is full, and the
	 * open itself sleeps without fdplock.
	 */
	fdplock(p->p_fd);
	err = fd_falloc(p, &fp, &fd);
	fdpunlock(p->p_fd);
	if (err)
		goto out;
	if ((err = vn_open(p, dirfd, path, fflags | extra, mode, &vp)) != 0) {
		fdplock(p->p_fd);
		fdremove(p->p_fd, fd);
		fdpunlock(p->p_fd);
		closef(fp, p);
		goto out;
	}
	fp->f_type = DTYPE_VNODE;
	fp->f_flag = fflags & FMASK;
	fp->f_data = vp;
	fp->f_ops = &vnops;
	if (vp->v_type == VCHR && major(vp->v_rdev) == CDEV_FD) {
		err = fd_dupopen(p, fd, minor(vp->v_rdev), fflags,
		    (oflags & O_CLOEXEC) ? UF_EXCLOSE : 0);
		closef(fp, p);
		retval[0] = fd;
		goto out;
	}
	fdplock(p->p_fd);
	fdinsert(p->p_fd, fd, (oflags & O_CLOEXEC) ? UF_EXCLOSE : 0, fp);
	fdpunlock(p->p_fd);
	FRELE(fp, p);
	retval[0] = fd;
out:
	pathfree(path);
	return err;
}

int
sys_open(SYSARGS)
{
	return do_open(p, AT_FDCWD, (void *)args[0], (int)args[1],
	    (mode_t)args[2], retval, 0);
}

int
sys_openat(SYSARGS)
{
	return do_open(p, (int)args[0], (void *)args[1], (int)args[2],
	    (mode_t)args[3], retval, 0);
}

int
sys_close(SYSARGS)
{
	return fdclose(p, (int)args[0]);
}

/* ---- stat ---- */

static int
do_stat(struct proc *p, int dirfd, const char *upath, struct stat *usb,
    int follow)
{
	char *path = pathbuf();
	struct nameidata nd;
	struct stat sb;
	int err;

	if ((err = copyinstr(upath, path, MAXPATHLEN, NULL)) != 0)
		goto out;
	ndinit(&nd, LOOKUP, follow ? FOLLOW : 0, p, dirfd, path);
	if ((err = namei(&nd)) != 0)
		goto out;
	err = vn_stat(nd.ni_vp, &sb);
	nddone(&nd);
	if (err == 0)
		err = copyout(&sb, usb, sizeof(sb));
out:
	pathfree(path);
	return err;
}

int
sys_stat(SYSARGS)
{
	return do_stat(p, AT_FDCWD, (void *)args[0], (void *)args[1], 1);
}

int
sys_lstat(SYSARGS)
{
	return do_stat(p, AT_FDCWD, (void *)args[0], (void *)args[1], 0);
}

int
sys_fstatat(SYSARGS)
{
	int flag = (int)args[3];

	if (flag & ~AT_SYMLINK_NOFOLLOW)
		return EINVAL;
	return do_stat(p, (int)args[0], (void *)args[1], (void *)args[2],
	    !(flag & AT_SYMLINK_NOFOLLOW));
}

int
sys_fstat(SYSARGS)
{
	struct file *fp = fd_getfile(p->p_fd, (int)args[0]);
	struct stat sb;
	int err;

	if (fp == NULL)
		return EBADF;
	err = fp->f_ops->fo_stat(fp, &sb, p);
	FRELE(fp, p);
	if (err)
		return err;
	return copyout(&sb, (void *)args[1], sizeof(sb));
}

/* ---- access ---- */

static int
do_access(struct proc *p, int dirfd, const char *upath, int amode, int flag)
{
	char *path = pathbuf();
	struct nameidata nd;
	struct ucred *cr = p->p_ucred, *rcr = NULL;
	int err;

	if ((err = copyinstr(upath, path, MAXPATHLEN, NULL)) != 0)
		goto out;
	if (amode & ~(R_OK | W_OK | X_OK)) {
		err = EINVAL;
		goto out;
	}
	if (!(flag & AT_EACCESS)) {
		/* check with the real ids */
		rcr = crdup(cr);
		rcr->cr_uid = cr->cr_ruid;
		rcr->cr_gid = cr->cr_rgid;
		cr = rcr;
	}
	ndinit(&nd, LOOKUP, (flag & AT_SYMLINK_NOFOLLOW) ? 0 : FOLLOW, p,
	    dirfd, path);
	if ((err = namei(&nd)) == 0) {
		if (amode)
			err = vn_access(nd.ni_vp, amode, cr);
		nddone(&nd);
	}
	if (rcr)
		crfree(rcr);
out:
	pathfree(path);
	return err;
}

int
sys_access(SYSARGS)
{
	return do_access(p, AT_FDCWD, (void *)args[0], (int)args[1], 0);
}

int
sys_faccessat(SYSARGS)
{
	return do_access(p, (int)args[0], (void *)args[1], (int)args[2],
	    (int)args[3]);
}

/* ---- directories ---- */

static int
change_dir(struct proc *p, struct vnode *vp, struct vnode **slot)
{
	int err;

	if (vp->v_type != VDIR)
		return ENOTDIR;
	if ((err = vn_access(vp, X_OK, p->p_ucred)) != 0)
		return err;
	vref(vp);
	if (*slot)
		vrele(*slot);
	*slot = vp;
	return 0;
}

int
sys_chdir(SYSARGS)
{
	char *path = pathbuf();
	struct nameidata nd;
	int err;

	if ((err = copyinstr((void *)args[0], path, MAXPATHLEN, NULL)) == 0) {
		ndinit(&nd, LOOKUP, FOLLOW, p, AT_FDCWD, path);
		if ((err = namei(&nd)) == 0) {
			err = change_dir(p, nd.ni_vp, &p->p_p->ps_cwd);
			nddone(&nd);
		}
	}
	pathfree(path);
	return err;
}

int
sys_fchdir(SYSARGS)
{
	struct file *fp;
	int err;

	if ((err = getvnode(p, (int)args[0], &fp)) != 0)
		return err;
	err = change_dir(p, fp->f_data, &p->p_p->ps_cwd);
	FRELE(fp, p);
	return err;
}

int
sys_chroot(SYSARGS)
{
	char *path = pathbuf();
	struct nameidata nd;
	int err;

	if ((err = suser(p)) == 0 &&
	    (err = copyinstr((void *)args[0], path, MAXPATHLEN, NULL)) == 0) {
		ndinit(&nd, LOOKUP, FOLLOW, p, AT_FDCWD, path);
		if ((err = namei(&nd)) == 0) {
			err = change_dir(p, nd.ni_vp, &p->p_p->ps_root);
			nddone(&nd);
		}
	}
	pathfree(path);
	return err;
}

static int
do_mknod(struct proc *p, int dirfd, const char *upath, mode_t mode, dev_t dev,
    int isdir)
{
	char *path = pathbuf();
	struct nameidata nd;
	struct vattr va;
	struct vnode *vp;
	int err;

	if ((err = copyinstr(upath, path, MAXPATHLEN, NULL)) != 0)
		goto out;
	ndinit(&nd, CREATE, 0, p, dirfd, path);
	if (!isdir)
		nd.ni_pledge = PLEDGE_DPATH;
	if ((err = namei(&nd)) != 0)
		goto out;
	if (nd.ni_vp) {
		err = EEXIST;
		goto done;
	}
	if (!isdir && (nd.ni_flags & TRAILINGSLASH)) {
		err = ENOENT;
		goto done;
	}
	if ((err = vn_access(nd.ni_dvp, W_OK, p->p_ucred)) != 0)
		goto done;
	memset(&va, 0xff, sizeof(va));
	va.va_mode = mode & ~p->p_p->ps_umask & ALLPERMS;
	va.va_rdev = dev;
	if (isdir)
		va.va_type = VDIR;
	else switch (mode & S_IFMT) {
	case S_IFCHR: va.va_type = VCHR; break;
	case S_IFBLK: va.va_type = VBLK; break;
	case S_IFIFO: va.va_type = VFIFO; break;
	case S_IFREG: case 0: va.va_type = VREG; break;
	default:
		err = EINVAL;
		goto done;
	}
	if ((va.va_type == VCHR || va.va_type == VBLK) &&
	    (err = suser(p)) != 0)
		goto done;
	err = VOP(nd.ni_dvp, create)(nd.ni_dvp, &nd.ni_cnd, &va, &vp);
	if (err == 0) {
		VN_KNOTE(nd.ni_dvp, NOTE_WRITE | (isdir ? NOTE_LINK : 0));
		vrele(vp);
	}
done:
	nddone(&nd);
out:
	pathfree(path);
	return err;
}

int
sys_mkdir(SYSARGS)
{
	return do_mknod(p, AT_FDCWD, (void *)args[0], (mode_t)args[1], 0, 1);
}

int
sys_mkdirat(SYSARGS)
{
	return do_mknod(p, (int)args[0], (void *)args[1], (mode_t)args[2], 0, 1);
}

int
sys_mknod(SYSARGS)
{
	return do_mknod(p, AT_FDCWD, (void *)args[0], (mode_t)args[1],
	    (dev_t)args[2], 0);
}

int
sys_mknodat(SYSARGS)
{
	return do_mknod(p, (int)args[0], (void *)args[1], (mode_t)args[2],
	    (dev_t)args[3], 0);
}

int
sys_mkfifo(SYSARGS)
{
	return do_mknod(p, AT_FDCWD, (void *)args[0],
	    ((mode_t)args[1] & ALLPERMS) | S_IFIFO, 0, 0);
}

int
sys_mkfifoat(SYSARGS)		/* wave1-ipc */
{
	return do_mknod(p, (int)args[0], (void *)args[1],
	    ((mode_t)args[2] & ALLPERMS) | S_IFIFO, 0, 0);
}

static int
sticky_ok(struct proc *p, struct vnode *dvp, struct vnode *vp)
{
	struct vattr dva, va;

	if (p->p_ucred->cr_uid == 0)
		return 1;
	if (VOP(dvp, getattr)(dvp, &dva) || !(dva.va_mode & S_ISTXT))
		return 1;
	if (VOP(vp, getattr)(vp, &va))
		return 0;
	return va.va_uid == p->p_ucred->cr_uid ||
	    dva.va_uid == p->p_ucred->cr_uid;
}

static int
do_unlink(struct proc *p, int dirfd, const char *upath, int flag)
{
	char *path = pathbuf();
	struct nameidata nd;
	int err;

	if ((err = copyinstr(upath, path, MAXPATHLEN, NULL)) != 0)
		goto out;
	ndinit(&nd, DELETE, 0, p, dirfd, path);
	if ((err = namei(&nd)) != 0)
		goto out;
	if (nd.ni_vp == NULL) {
		err = ENOENT;
		goto done;
	}
	if ((err = vn_access(nd.ni_dvp, W_OK, p->p_ucred)) != 0)
		goto done;
	if (!sticky_ok(p, nd.ni_dvp, nd.ni_vp)) {
		err = EPERM;
		goto done;
	}
	if (nd.ni_vp->v_flag & VROOT) {
		err = EBUSY;
		goto done;
	}
	if (flag & AT_REMOVEDIR) {
		if (nd.ni_vp->v_type != VDIR)
			err = ENOTDIR;
		else if (nd.ni_cnd.cn_namelen == 1 &&
		    nd.ni_cnd.cn_nameptr[0] == '.')
			err = EINVAL;
		else if ((err = VOP(nd.ni_dvp, rmdir)(nd.ni_dvp, &nd.ni_cnd,
		    nd.ni_vp)) == 0) {
			VN_KNOTE(nd.ni_vp, NOTE_DELETE);
			VN_KNOTE(nd.ni_dvp, NOTE_WRITE | NOTE_LINK);
		}
	} else {
		if (nd.ni_vp->v_type == VDIR)
			err = EPERM;
		else if ((err = VOP(nd.ni_dvp, remove)(nd.ni_dvp, &nd.ni_cnd,
		    nd.ni_vp)) == 0) {
			VN_KNOTE(nd.ni_vp, NOTE_DELETE);
			VN_KNOTE(nd.ni_dvp, NOTE_WRITE);
		}
	}
done:
	nddone(&nd);
out:
	pathfree(path);
	return err;
}

int
sys_unlink(SYSARGS)
{
	return do_unlink(p, AT_FDCWD, (void *)args[0], 0);
}

int
sys_rmdir(SYSARGS)
{
	return do_unlink(p, AT_FDCWD, (void *)args[0], AT_REMOVEDIR);
}

int
sys_unlinkat(SYSARGS)
{
	return do_unlink(p, (int)args[0], (void *)args[1], (int)args[2]);
}

static int
do_link(struct proc *p, int fd1, const char *u1, int fd2, const char *u2,
    int flag)
{
	char *p1 = pathbuf(), *p2 = pathbuf();
	struct nameidata nd, tnd;
	int err;

	if ((err = copyinstr(u1, p1, MAXPATHLEN, NULL)) ||
	    (err = copyinstr(u2, p2, MAXPATHLEN, NULL)))
		goto out;
	ndinit(&nd, LOOKUP, (flag & AT_SYMLINK_FOLLOW) ? FOLLOW : 0, p, fd1,
	    p1);
	if ((err = namei(&nd)) != 0)
		goto out;
	ndinit(&tnd, CREATE, 0, p, fd2, p2);
	if ((err = namei(&tnd)) == 0) {
		if (tnd.ni_vp)
			err = EEXIST;
		else if ((err = vn_access(tnd.ni_dvp, W_OK, p->p_ucred)) == 0 &&
		    (err = VOP(tnd.ni_dvp, link)(tnd.ni_dvp, &tnd.ni_cnd,
		    nd.ni_vp)) == 0) {
			VN_KNOTE(nd.ni_vp, NOTE_LINK);
			VN_KNOTE(tnd.ni_dvp, NOTE_WRITE);
		}
		nddone(&tnd);
	}
	nddone(&nd);
out:
	pathfree(p1);
	pathfree(p2);
	return err;
}

int
sys_link(SYSARGS)
{
	return do_link(p, AT_FDCWD, (void *)args[0], AT_FDCWD, (void *)args[1],
	    AT_SYMLINK_FOLLOW);
}

int
sys_linkat(SYSARGS)
{
	return do_link(p, (int)args[0], (void *)args[1], (int)args[2],
	    (void *)args[3], (int)args[4]);
}

static int
do_symlink(struct proc *p, const char *utarget, int dirfd, const char *upath)
{
	char *target = pathbuf(), *path = pathbuf();
	struct nameidata nd;
	struct vattr va;
	struct vnode *vp;
	int err;

	if ((err = copyinstr(utarget, target, MAXPATHLEN, NULL)) ||
	    (err = copyinstr(upath, path, MAXPATHLEN, NULL)))
		goto out;
	ndinit(&nd, CREATE, 0, p, dirfd, path);
	if ((err = namei(&nd)) != 0)
		goto out;
	if (nd.ni_vp)
		err = EEXIST;
	else if ((err = vn_access(nd.ni_dvp, W_OK, p->p_ucred)) == 0) {
		memset(&va, 0xff, sizeof(va));
		va.va_mode = ACCESSPERMS & ~p->p_p->ps_umask;
		err = VOP(nd.ni_dvp, symlink)(nd.ni_dvp, &nd.ni_cnd, &va,
		    target, &vp);
		if (err == 0) {
			VN_KNOTE(nd.ni_dvp, NOTE_WRITE);
			vrele(vp);
		}
	}
	nddone(&nd);
out:
	pathfree(target);
	pathfree(path);
	return err;
}

int
sys_symlink(SYSARGS)
{
	return do_symlink(p, (void *)args[0], AT_FDCWD, (void *)args[1]);
}

int
sys_symlinkat(SYSARGS)
{
	return do_symlink(p, (void *)args[0], (int)args[1], (void *)args[2]);
}

static int
do_readlink(struct proc *p, int dirfd, const char *upath, char *ubuf,
    size_t len, register_t *retval)
{
	char *path = pathbuf();
	struct nameidata nd;
	struct iovec iov = { ubuf, len };
	struct uio uio = { &iov, 1, 0, len, UIO_USERSPACE, UIO_READ, p };
	int err;

	if ((err = copyinstr(upath, path, MAXPATHLEN, NULL)) != 0)
		goto out;
	ndinit(&nd, LOOKUP, 0, p, dirfd, path);
	if ((err = namei(&nd)) != 0)
		goto out;
	if (nd.ni_vp->v_type != VLNK)
		err = EINVAL;
	else
		err = VOP(nd.ni_vp, readlink)(nd.ni_vp, &uio);
	nddone(&nd);
	retval[0] = len - uio.uio_resid;
out:
	pathfree(path);
	return err;
}

int
sys_readlink(SYSARGS)
{
	return do_readlink(p, AT_FDCWD, (void *)args[0], (void *)args[1],
	    (size_t)args[2], retval);
}

int
sys_readlinkat(SYSARGS)
{
	return do_readlink(p, (int)args[0], (void *)args[1], (void *)args[2],
	    (size_t)args[3], retval);
}

static int
do_rename(struct proc *p, int fd1, const char *u1, int fd2, const char *u2)
{
	char *p1 = pathbuf(), *p2 = pathbuf();
	struct nameidata fnd, tnd;
	int err;

	if ((err = copyinstr(u1, p1, MAXPATHLEN, NULL)) ||
	    (err = copyinstr(u2, p2, MAXPATHLEN, NULL)))
		goto out;
	ndinit(&fnd, DELETE, 0, p, fd1, p1);
	fnd.ni_pledge |= PLEDGE_RPATH;
	fnd.ni_unveil |= UNVEIL_READ;
	if ((err = namei(&fnd)) != 0)
		goto out;
	if (fnd.ni_vp == NULL) {
		err = ENOENT;
		nddone(&fnd);
		goto out;
	}
	ndinit(&tnd, RENAME, 0, p, fd2, p2);
	if ((err = namei(&tnd)) == 0) {
		struct vnode *fvp = fnd.ni_vp, *tvp = tnd.ni_vp;
		if ((fnd.ni_cnd.cn_namelen == 1 &&
		    fnd.ni_cnd.cn_nameptr[0] == '.') ||
		    (fnd.ni_cnd.cn_namelen == 2 &&
		    memcmp(fnd.ni_cnd.cn_nameptr, "..", 2) == 0))
			err = EINVAL;
		else if (tvp && fvp->v_type == VDIR && tvp->v_type != VDIR)
			err = ENOTDIR;
		else if (tvp && fvp->v_type != VDIR && tvp->v_type == VDIR)
			err = EISDIR;
		else if ((tnd.ni_flags & TRAILINGSLASH) &&
		    fvp->v_type != VDIR)
			err = ENOTDIR;
		else if ((err = vn_access(fnd.ni_dvp, W_OK, p->p_ucred)) == 0 &&
		    (err = vn_access(tnd.ni_dvp, W_OK, p->p_ucred)) == 0) {
			if (!sticky_ok(p, fnd.ni_dvp, fvp) ||
			    (tvp && !sticky_ok(p, tnd.ni_dvp, tvp)))
				err = EPERM;
			else if ((err = VOP(fnd.ni_dvp, rename)(fnd.ni_dvp,
			    &fnd.ni_cnd, fvp, tnd.ni_dvp, &tnd.ni_cnd,
			    tvp)) == 0) {
				VN_KNOTE(fvp, NOTE_RENAME);
				VN_KNOTE(fnd.ni_dvp, NOTE_WRITE);
				if (tnd.ni_dvp != fnd.ni_dvp)
					VN_KNOTE(tnd.ni_dvp, NOTE_WRITE);
				if (tvp)
					VN_KNOTE(tvp, NOTE_DELETE);
			}
		}
		nddone(&tnd);
	}
	nddone(&fnd);
out:
	pathfree(p1);
	pathfree(p2);
	return err;
}

int
sys_rename(SYSARGS)
{
	return do_rename(p, AT_FDCWD, (void *)args[0], AT_FDCWD,
	    (void *)args[1]);
}

int
sys_renameat(SYSARGS)
{
	return do_rename(p, (int)args[0], (void *)args[1], (int)args[2],
	    (void *)args[3]);
}

/* ---- attributes ---- */

static int
setattr_path(struct proc *p, int dirfd, const char *upath, int follow,
    struct vattr *va, int needowner)
{
	char *path = pathbuf();
	struct nameidata nd;
	int err;

	if ((err = copyinstr(upath, path, MAXPATHLEN, NULL)) != 0)
		goto out;
	ndinit(&nd, LOOKUP, follow ? FOLLOW : 0, p, dirfd, path);
	nd.ni_pledge |= va->va_uid != (uid_t)-1 || va->va_gid != (gid_t)-1 ?
	    PLEDGE_CHOWN : PLEDGE_FATTR;
	nd.ni_unveil = UNVEIL_WRITE;
	if ((err = namei(&nd)) != 0)
		goto out;
	if (needowner && p->p_ucred->cr_uid != 0) {
		struct vattr cur;
		if ((err = VOP(nd.ni_vp, getattr)(nd.ni_vp, &cur)) == 0 &&
		    cur.va_uid != p->p_ucred->cr_uid)
			err = EPERM;
	}
	if (err == 0) {
		if (!VOP(nd.ni_vp, setattr))
			err = EOPNOTSUPP;
		else if ((err = VOP(nd.ni_vp, setattr)(nd.ni_vp, va)) == 0)
			VN_KNOTE(nd.ni_vp, setattr_hint(va));
	}
	nddone(&nd);
out:
	pathfree(path);
	return err;
}

static int
setattr_fd(struct proc *p, int fd, struct vattr *va, int needowner)
{
	struct file *fp;
	struct vnode *vp;
	int err;

	if ((err = getvnode(p, fd, &fp)) != 0)
		return err;
	vp = fp->f_data;
	if (needowner && p->p_ucred->cr_uid != 0) {
		struct vattr cur;
		if ((err = VOP(vp, getattr)(vp, &cur)) != 0)
			goto out;
		if (cur.va_uid != p->p_ucred->cr_uid) {
			err = EPERM;
			goto out;
		}
	}
	if (!VOP(vp, setattr))
		err = EOPNOTSUPP;
	else if ((err = VOP(vp, setattr)(vp, va)) == 0)
		VN_KNOTE(vp, setattr_hint(va));
out:
	FRELE(fp, p);
	return err;
}

static void
va_null(struct vattr *va)
{
	memset(va, 0xff, sizeof(*va));
}

int
sys_chmod(SYSARGS)
{
	struct vattr va;
	va_null(&va);
	va.va_mode = (mode_t)args[1] & ALLPERMS;
	return setattr_path(p, AT_FDCWD, (void *)args[0], 1, &va, 1);
}

int
sys_fchmod(SYSARGS)
{
	struct vattr va;
	va_null(&va);
	va.va_mode = (mode_t)args[1] & ALLPERMS;
	return setattr_fd(p, (int)args[0], &va, 1);
}

int
sys_fchmodat(SYSARGS)
{
	struct vattr va;
	va_null(&va);
	va.va_mode = (mode_t)args[2] & ALLPERMS;
	return setattr_path(p, (int)args[0], (void *)args[1],
	    !((int)args[3] & AT_SYMLINK_NOFOLLOW), &va, 1);
}

static int
chown_check(struct proc *p, uid_t uid, gid_t gid)
{
	int err = pledge_chown(p, uid, gid);

	if (err)
		return err;
	if (p->p_ucred->cr_uid == 0)
		return 0;
	if (uid != (uid_t)-1 && uid != p->p_ucred->cr_uid)
		return EPERM;
	return 0;
}

int
sys_chown(SYSARGS)
{
	struct vattr va;
	int err = chown_check(p, (uid_t)args[1], (gid_t)args[2]);
	if (err)
		return err;
	va_null(&va);
	va.va_uid = (uid_t)args[1];
	va.va_gid = (gid_t)args[2];
	return setattr_path(p, AT_FDCWD, (void *)args[0], 1, &va, 1);
}

int
sys_lchown(SYSARGS)
{
	struct vattr va;
	int err = chown_check(p, (uid_t)args[1], (gid_t)args[2]);
	if (err)
		return err;
	va_null(&va);
	va.va_uid = (uid_t)args[1];
	va.va_gid = (gid_t)args[2];
	return setattr_path(p, AT_FDCWD, (void *)args[0], 0, &va, 1);
}

int
sys_fchown(SYSARGS)
{
	struct vattr va;
	int err = chown_check(p, (uid_t)args[1], (gid_t)args[2]);
	if (err)
		return err;
	va_null(&va);
	va.va_uid = (uid_t)args[1];
	va.va_gid = (gid_t)args[2];
	return setattr_fd(p, (int)args[0], &va, 1);
}

int
sys_fchownat(SYSARGS)
{
	struct vattr va;
	int err = chown_check(p, (uid_t)args[2], (gid_t)args[3]);
	if (err)
		return err;
	va_null(&va);
	va.va_uid = (uid_t)args[2];
	va.va_gid = (gid_t)args[3];
	return setattr_path(p, (int)args[0], (void *)args[1],
	    !((int)args[4] & AT_SYMLINK_NOFOLLOW), &va, 1);
}

static int
times_from_user(const struct timespec *uts, struct vattr *va)
{
	struct timespec ts[2], now;
	int err;

	vfs_timestamp(&now);
	if (uts == NULL) {
		ts[0] = ts[1] = now;
	} else {
		if ((err = copyin(uts, ts, sizeof(ts))) != 0)
			return err;
		for (int i = 0; i < 2; i++) {
			if (ts[i].tv_nsec == UTIME_NOW)
				ts[i] = now;
			else if (ts[i].tv_nsec == UTIME_OMIT)
				ts[i].tv_nsec = VNOVAL;
			else if (ts[i].tv_nsec < 0 || ts[i].tv_nsec >= 1000000000)
				return EINVAL;
		}
	}
	va->va_atime = ts[0];
	va->va_mtime = ts[1];
	return 0;
}

int
sys_utimensat(SYSARGS)
{
	struct vattr va;
	int err;

	va_null(&va);
	if ((err = times_from_user((void *)args[2], &va)) != 0)
		return err;
	return setattr_path(p, (int)args[0], (void *)args[1],
	    !((int)args[3] & AT_SYMLINK_NOFOLLOW), &va, 0);
}

int
sys_futimens(SYSARGS)
{
	struct vattr va;
	int err;

	va_null(&va);
	if ((err = times_from_user((void *)args[1], &va)) != 0)
		return err;
	return setattr_fd(p, (int)args[0], &va, 0);
}

static int
tv_to_ts(const struct timeval *utv, struct timespec *ts2)
{
	struct timeval tv[2];
	int err;

	if ((err = copyin(utv, tv, sizeof(tv))) != 0)
		return err;
	for (int i = 0; i < 2; i++) {
		ts2[i].tv_sec = tv[i].tv_sec;
		ts2[i].tv_nsec = tv[i].tv_usec * 1000;
	}
	return 0;
}

int
sys_utimes(SYSARGS)
{
	struct vattr va;
	struct timespec ts[2];
	int err;

	va_null(&va);
	if (args[1]) {
		if ((err = tv_to_ts((void *)args[1], ts)) != 0)
			return err;
		va.va_atime = ts[0];
		va.va_mtime = ts[1];
	} else {
		vfs_timestamp(&va.va_atime);
		va.va_mtime = va.va_atime;
	}
	return setattr_path(p, AT_FDCWD, (void *)args[0], 1, &va, 0);
}

int
sys_futimes(SYSARGS)
{
	struct vattr va;
	struct timespec ts[2];
	int err;

	va_null(&va);
	if (args[1]) {
		if ((err = tv_to_ts((void *)args[1], ts)) != 0)
			return err;
		va.va_atime = ts[0];
		va.va_mtime = ts[1];
	} else {
		vfs_timestamp(&va.va_atime);
		va.va_mtime = va.va_atime;
	}
	return setattr_fd(p, (int)args[0], &va, 0);
}

int
sys_truncate(SYSARGS)
{
	char *path = pathbuf();
	struct nameidata nd;
	struct vattr va;
	int err;

	if ((off_t)args[1] < 0) {
		pathfree(path);
		return EINVAL;
	}
	if ((err = copyinstr((void *)args[0], path, MAXPATHLEN, NULL)) == 0) {
		ndinit(&nd, LOOKUP, FOLLOW, p, AT_FDCWD, path);
		nd.ni_pledge = PLEDGE_WPATH;
		nd.ni_unveil = UNVEIL_WRITE;
		if ((err = namei(&nd)) == 0) {
			if (nd.ni_vp->v_type == VDIR)
				err = EISDIR;
			else if (nd.ni_vp->v_textcount > 0)
				err = ETXTBSY;
			else if ((err = vn_access(nd.ni_vp, W_OK,
			    p->p_ucred)) == 0) {
				va_null(&va);
				va.va_size = (off_t)args[1];
				if ((err = VOP(nd.ni_vp, setattr)(nd.ni_vp,
				    &va)) == 0)
					VN_KNOTE(nd.ni_vp, setattr_hint(&va));
			}
			nddone(&nd);
		}
	}
	pathfree(path);
	return err;
}

int
sys_ftruncate(SYSARGS)
{
	struct file *fp;
	struct vattr va;
	int err;

	if ((err = getvnode(p, (int)args[0], &fp)) != 0)
		return err;
	if (!(fp->f_flag & FWRITE) || (off_t)args[1] < 0)
		err = EINVAL;
	else if (((struct vnode *)fp->f_data)->v_textcount > 0)
		err = ETXTBSY;
	else {
		va_null(&va);
		va.va_size = (off_t)args[1];
		if ((err = VOP((struct vnode *)fp->f_data,
		    setattr)(fp->f_data, &va)) == 0)
			VN_KNOTE((struct vnode *)fp->f_data,
			    setattr_hint(&va));
	}
	FRELE(fp, p);
	return err;
}

int
sys_fsync(SYSARGS)
{
	struct file *fp;
	int err;

	if ((err = getvnode(p, (int)args[0], &fp)) != 0)
		return err;
	err = VOP((struct vnode *)fp->f_data, fsync) ?
	    VOP((struct vnode *)fp->f_data, fsync)(fp->f_data) : 0;
	FRELE(fp, p);
	return err;
}

int
sys_sync(SYSARGS)
{
	struct mount *mp;

	srw_enter_shared(&vfs_mountlock);
	TAILQ_FOREACH(mp, &mountlist, mnt_list) {
		uvn_sync(mp);
		vfs_sync_mount(mp);
	}
	srw_exit(&vfs_mountlock);
	return 0;
}

int
sys_umask(SYSARGS)
{
	retval[0] = p->p_p->ps_umask;
	p->p_p->ps_umask = (mode_t)args[0] & ALLPERMS;
	return 0;
}

static int lseek_file(struct proc *, struct file *, off_t, int, register_t *);

int
sys_lseek(SYSARGS)
{
	struct file *fp = fd_getfile(p->p_fd, (int)args[0]);
	int err;

	if (fp == NULL)
		return EBADF;
	err = lseek_file(p, fp, (off_t)args[1], (int)args[2], retval);
	FRELE(fp, p);
	return err;
}

static int
lseek_file(struct proc *p, struct file *fp, off_t off, int whence,
    register_t *retval)
{
	struct vattr va;
	struct vnode *vp;
	int err;

	if (fp->f_type != DTYPE_VNODE)
		return ESPIPE;
	vp = fp->f_data;
	if (vp->v_type == VFIFO)
		return ESPIPE;
	int lk = foffset_locks(fp);
	off_t cur = lk ? foffset_lock(fp) : fp->f_offset;

	err = 0;
	switch (whence) {
	case SEEK_CUR:
		off += cur;
		break;
	case SEEK_END:
		if ((err = VOP(vp, getattr)(vp, &va)) == 0)
			off += va.va_size;
		break;
	case SEEK_SET:
		break;
	default:
		err = EINVAL;
	}
	if (err == 0 && off < 0 && vp->v_type != VCHR)
		err = EINVAL;
	if (err == 0) {
		cur = off;
		retval[0] = off;
	}
	if (lk)
		foffset_unlock(fp, cur);
	else if (err == 0)
		fp->f_offset = cur;
	return err;
}

int
sys_getdents(SYSARGS)
{
	struct file *fp;
	struct vnode *vp;
	size_t len = (size_t)args[2];
	struct iovec iov = { (void *)args[1], len };
	struct uio uio;
	int err, eof;

	if ((err = getvnode(p, (int)args[0], &fp)) != 0)
		return err;
	vp = fp->f_data;
	if (vp->v_type != VDIR)
		err = ENOTDIR;
	else if (len < DIRENT_RECSIZE(1))
		err = EINVAL;
	else {
		off_t off = foffset_lock(fp);
		uio = (struct uio){ &iov, 1, off, len, UIO_USERSPACE,
		    UIO_READ, p };
		if ((err = VOP(vp, readdir)(vp, &uio, &eof)) == 0) {
			off = uio.uio_offset;
			retval[0] = len - uio.uio_resid;
		}
		foffset_unlock(fp, off);
	}
	FRELE(fp, p);
	return err;
}

/*
 * __getcwd: climb ".." and find each directory's name in its parent by
 * matching inode numbers.
 */
static int
dir_name_in_parent(struct vnode *dvp, ino_t ino, char *name, size_t namesz)
{
	char *buf = malloc(4096, M_TEMP, M_WAITOK);
	off_t off = 0;
	int err, eof, found = 0;

	do {
		struct iovec iov = { buf, 4096 };
		struct uio uio = { &iov, 1, off, 4096, UIO_SYSSPACE,
		    UIO_READ, curproc };
		if ((err = VOP(dvp, readdir)(dvp, &uio, &eof)) != 0)
			break;
		size_t got = 4096 - uio.uio_resid;
		if (got == 0)
			break;
		for (size_t o = 0; o < got;) {
			struct dirent *d = (struct dirent *)(buf + o);
			if (d->d_fileno == ino && strcmp(d->d_name, ".") &&
			    strcmp(d->d_name, "..")) {
				strlcpy(name, d->d_name, namesz);
				found = 1;
				break;
			}
			o += d->d_reclen;
		}
		off = uio.uio_offset;
	} while (!found && !eof);
	free(buf, M_TEMP, 4096);
	if (err)
		return err;
	return found ? 0 : ENOENT;
}

/*
 * Absolute path of directory vp, written right-aligned into path[0..MAXPATHLEN)
 * ending at path[MAXPATHLEN-1] = NUL; *posp receives the start index.
 */
static int
dir_path(struct proc *p, struct vnode *vp, char *path, size_t *posp)
{
	struct vnode *root = p->p_p->ps_root ? p->p_p->ps_root : rootvnode;
	size_t pos = MAXPATHLEN - 1;
	char name[256];
	int err = 0;

	path[pos] = 0;
	vref(vp);
	while (vp != root) {
		struct vattr va;
		struct componentname cn = { "..", 2 };
		struct vnode *pvp;

		while (vp != root && (vp->v_flag & VROOT) && vp->v_mount &&
		    vp->v_mount->mnt_vnodecovered) {
			struct vnode *c = vp->v_mount->mnt_vnodecovered;
			vref(c);
			vrele(vp);
			vp = c;
		}
		if (vp == root)
			break;
		if ((err = VOP(vp, getattr)(vp, &va)) != 0)
			break;
		if ((err = VOP(vp, lookup)(vp, &cn, &pvp)) != 0)
			break;
		if (pvp == vp) {
			vrele(pvp);
			break;
		}
		err = dir_name_in_parent(pvp, va.va_fileid, name, sizeof(name));
		vrele(vp);
		vp = pvp;
		if (err)
			break;
		size_t n = strlen(name);
		if (n + 1 > pos) {
			err = ERANGE;
			break;
		}
		pos -= n;
		memcpy(path + pos, name, n);
		path[--pos] = '/';
	}
	vrele(vp);
	if (err == 0 && pos == MAXPATHLEN - 1)
		path[--pos] = '/';
	*posp = pos;
	return err;
}

int
sys___getcwd(SYSARGS)
{
	char *ubuf = (char *)args[0];
	size_t len = (size_t)args[1], pos;
	char *path = pathbuf();
	struct vnode *root = p->p_p->ps_root ? p->p_p->ps_root : rootvnode;
	int err;

	err = dir_path(p, p->p_p->ps_cwd ? p->p_p->ps_cwd : root, path, &pos);
	if (err == 0) {
		size_t n = MAXPATHLEN - pos;	/* includes NUL */
		if (n > len)
			err = ERANGE;
		else
			err = copyout(path + pos, ubuf, n);
		retval[0] = n;
	}
	pathfree(path);
	return err;
}

int
sys___realpath(SYSARGS)
{
	char *in = pathbuf(), *out = pathbuf();
	struct nameidata nd;
	size_t pos;
	int err;

	if ((err = copyinstr((void *)args[0], in, MAXPATHLEN, NULL)) != 0)
		goto done;
	ndinit(&nd, LOOKUP, FOLLOW | WANTPARENT, p, AT_FDCWD, in);
	if ((err = namei(&nd)) != 0)
		goto done;
	if (nd.ni_vp->v_type == VDIR) {
		err = dir_path(p, nd.ni_vp, out, &pos);
	} else {
		err = dir_path(p, nd.ni_dvp, out, &pos);
		if (err == 0) {
			/* append "/name" (left-shift into a fresh buffer) */
			size_t dl = MAXPATHLEN - 1 - pos;
			size_t nl = nd.ni_cnd.cn_namelen;
			if (dl + 1 + nl + 1 > MAXPATHLEN)
				err = ENAMETOOLONG;
			else {
				memmove(out, out + pos, dl);
				if (dl > 1 || out[0] != '/')
					out[dl++] = '/';
				memcpy(out + dl, nd.ni_cnd.cn_nameptr, nl);
				out[dl + nl] = 0;
				pos = 0;
				memmove(out + MAXPATHLEN - 1 - (dl + nl), out,
				    dl + nl + 1);
				pos = MAXPATHLEN - 1 - (dl + nl);
			}
		}
	}
	nddone(&nd);
	if (err == 0)
		err = copyout(out + pos, (void *)args[1], MAXPATHLEN - pos);
done:
	pathfree(in);
	pathfree(out);
	return err;
}

/* ---- file system statistics ---- */
#include <sys/statfs.h>
#include <uvm/uvm_page.h>

size_t	tmpfs_avail(void);

static void
fill_statfs(struct mount *mp, struct statfs *sf)
{
	size_t total, freep;

	memset(sf, 0, sizeof(*sf));
	uvm_page_stats(&total, &freep);
	sf->f_flags = MNT_LOCAL;
	sf->f_bsize = sf->f_iosize = PAGE_SIZE;
	/* memory file systems share RAM: report it */
	sf->f_blocks = total;
	sf->f_bfree = sf->f_bavail = tmpfs_avail();
	sf->f_files = 1 << 20;
	sf->f_ffree = sf->f_favail = (1 << 20) - 1000;
	sf->f_fsid[0] = (int32_t)mp->mnt_dev;
	sf->f_namemax = 255;
	strlcpy(sf->f_fstypename, mp->mnt_type, sizeof(sf->f_fstypename));
	strlcpy(sf->f_mntonname, mp->mnt_on, sizeof(sf->f_mntonname));
	strlcpy(sf->f_mntfromname, mp->mnt_from, sizeof(sf->f_mntfromname));
	strlcpy(sf->f_mntfromspec, mp->mnt_from, sizeof(sf->f_mntfromspec));
	vfs_statfs_mount(mp, sf);	/* real numbers from the fs */
}

static int
statfs_vnode(struct vnode *vp, void *ubuf)
{
	struct statfs sf;

	if (vp->v_mount == NULL)
		return EINVAL;
	fill_statfs(vp->v_mount, &sf);
	return copyout(&sf, ubuf, sizeof(sf));
}

int
sys_statfs(SYSARGS)
{
	char *path = pathbuf();
	struct nameidata nd;
	int err;

	if ((err = copyinstr((void *)args[0], path, MAXPATHLEN, NULL)) == 0) {
		ndinit(&nd, LOOKUP, FOLLOW, p, AT_FDCWD, path);
		if ((err = namei(&nd)) == 0) {
			err = statfs_vnode(nd.ni_vp, (void *)args[1]);
			nddone(&nd);
		}
	}
	pathfree(path);
	return err;
}

int
sys_fstatfs(SYSARGS)
{
	struct file *fp;
	int err;

	if ((err = getvnode(p, (int)args[0], &fp)) != 0)
		return err;
	err = statfs_vnode(fp->f_data, (void *)args[1]);
	FRELE(fp, p);
	return err;
}

int
sys_getfsstat(SYSARGS)
{
	char *ubuf = (char *)args[0];
	size_t room = (size_t)args[1] / sizeof(struct statfs), n = 0;
	struct mount *mp;
	struct statfs sf;
	int err;

	srw_enter_shared(&vfs_mountlock);
	TAILQ_FOREACH(mp, &mountlist, mnt_list) {
		if (ubuf && n < room) {
			fill_statfs(mp, &sf);
			if ((err = copyout(&sf, ubuf + n * sizeof(sf),
			    sizeof(sf))) != 0) {
				srw_exit(&vfs_mountlock);
				return err;
			}
		}
		n++;
	}
	srw_exit(&vfs_mountlock);
	retval[0] = ubuf ? MIN(n, room) : n;
	return 0;
}

/* libc's own files, which some promises include: see pledge_namei() */
int
sys___pledge_open(SYSARGS)
{
	return do_open(p, AT_FDCWD, (void *)args[0], (int)args[1],
	    (mode_t)args[2], retval, FPLEDGEOPEN);
}

/* ---- file flags (chflags) ---- */

int
sys_chflags(SYSARGS)
{
	struct vattr va;
	va_null(&va);
	va.va_flags = (u_int)args[1];
	return setattr_path(p, AT_FDCWD, (void *)args[0], 1, &va, 1);
}

int
sys_chflagsat(SYSARGS)
{
	struct vattr va;
	va_null(&va);
	va.va_flags = (u_int)args[2];
	return setattr_path(p, (int)args[0], (void *)args[1],
	    !((int)args[3] & AT_SYMLINK_NOFOLLOW), &va, 1);
}

int
sys_fchflags(SYSARGS)
{
	struct vattr va;
	va_null(&va);
	va.va_flags = (u_int)args[1];
	return setattr_fd(p, (int)args[0], &va, 1);
}
