/* Pathname lookup. */
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/uio.h>
#include <sys/ktrace.h>
#include <sys/vnode.h>
#include <sys/file.h>
#include <sys/filedesc.h>
#include <sys/uio.h>
#include <sys/fcntl.h>
#include <sys/unistd.h>
#include <sys/pledge.h>

#define MAXSYMLINKS	32

void
ndinit(struct nameidata *ndp, int op, int flags, struct proc *p, int dirfd,
    const char *kpath)
{
	memset(ndp, 0, offsetof(struct nameidata, ni_buf));
	ndp->ni_op = op;
	ndp->ni_flags = flags;
	ndp->ni_proc = p;
	ndp->ni_dirfd = dirfd;
	ndp->ni_dirp = kpath;
	ndp->ni_loopcnt = 0;	/* lives after ni_buf: not covered above */
	/* what pledge(2) and unveil(2) check; the caller may know better */
	ndp->ni_pledge = op == LOOKUP ? PLEDGE_RPATH : PLEDGE_CPATH;
	ndp->ni_unveil = op == LOOKUP ? UNVEIL_READ : UNVEIL_CREATE;
}

void
nddone(struct nameidata *ndp)
{
	if (ndp->ni_dvp)
		vrele(ndp->ni_dvp);
	if (ndp->ni_vp)
		vrele(ndp->ni_vp);
	ndp->ni_dvp = ndp->ni_vp = NULL;
}

/*
 * Down through mount points.  vfs_mountlock keeps the mount on top from
 * going away before its root is referenced (an unmount then fails with
 * EBUSY); going up needs nothing, a referenced root pins its mount.
 */
static struct vnode *
crossmounts(struct vnode *vp)
{
	if (vp->v_type != VDIR || vp->v_mountedhere == NULL)
		return vp;
	srw_enter_shared(&vfs_mountlock);
	while (vp->v_type == VDIR && vp->v_mountedhere) {
		struct vnode *r = vp->v_mountedhere->mnt_root;
		vref(r);
		vrele_deferred(vp);	/* a covered directory stays referenced */
		vp = r;
	}
	srw_exit(&vfs_mountlock);
	return vp;
}

/*
 * The directory above dp, through mount points, referenced; dp itself at
 * the process's root.
 */
int
vn_parent(struct proc *p, struct vnode *dp, struct vnode **vpp)
{
	struct vnode *root = p->p_p->ps_root ? p->p_p->ps_root : rootvnode;
	struct componentname cn = { "..", 2 };
	int err = 0;

	vref(dp);
	while (dp != root && (dp->v_flag & VROOT) &&
	    dp->v_mount && dp->v_mount->mnt_vnodecovered) {
		struct vnode *c = dp->v_mount->mnt_vnodecovered;
		vref(c);
		vrele(dp);
		dp = c;
	}
	if (dp == root) {
		*vpp = dp;
		return 0;
	}
	err = VOP(dp, lookup)(dp, &cn, vpp);
	vrele(dp);
	return err;
}

/*
 * Walk ni_dirp.  On success ni_vp holds the target (NULL if it does not
 * exist and op is CREATE/RENAME), and ni_dvp the parent when WANTPARENT
 * or op != LOOKUP.  Both carry references; release with nddone().
 */
static int
namei_walk(struct nameidata *ndp, int wantparent)
{
	struct proc *p = ndp->ni_proc;
	struct vnode *dp, *vp, *root;
	char *cp, *next;
	int err;

	root = p->p_p->ps_root ? p->p_p->ps_root : rootvnode;
	if (ndp->ni_buf[0] == '/') {
		dp = root;
		vref(dp);
	} else if (ndp->ni_dirfd == AT_FDCWD) {
		dp = p->p_p->ps_cwd ? p->p_p->ps_cwd : root;
		vref(dp);
	} else {
		struct file *fp = fd_getfile(p->p_fd, ndp->ni_dirfd);
		if (fp == NULL)
			return EBADF;
		dp = fp->f_type == DTYPE_VNODE ? fp->f_data : NULL;
		if (dp == NULL || dp->v_type != VDIR) {
			FRELE(fp, p);
			return ENOTDIR;
		}
		vref(dp);
		FRELE(fp, p);
	}
	cp = ndp->ni_buf;

	for (;;) {
		struct componentname cn;
		int last, trailing = 0;

		while (*cp == '/')
			cp++;
		if (*cp == 0) {
			/* path was "/" or ended in slashes after a dir */
			if (ndp->ni_op != LOOKUP) {
				vrele(dp);
				return ndp->ni_op == CREATE ? EEXIST : EBUSY;
			}
			if (wantparent) {
				ndp->ni_dvp = dp;
				vref(dp);
			}
			ndp->ni_vp = dp;
			return 0;
		}
		for (next = cp; *next && *next != '/'; next++)
			;
		cn.cn_nameptr = cp;
		cn.cn_namelen = next - cp;
		if (cn.cn_namelen > 255) {
			vrele(dp);
			return ENAMETOOLONG;
		}
		if (*next == '/') {
			char *q = next;
			while (*q == '/')
				q++;
			trailing = (*q == 0);
		}
		last = (*next == 0) || trailing;

		if (dp->v_type != VDIR) {
			vrele(dp);
			return ENOTDIR;
		}
		if ((err = vn_access(dp, X_OK, p->p_ucred)) != 0) {
			vrele(dp);
			return err;
		}

		if (cn.cn_namelen == 2 && cp[0] == '.' && cp[1] == '.') {
			/* climb out of mounted file systems */
			while (dp != root && (dp->v_flag & VROOT) &&
			    dp->v_mount && dp->v_mount->mnt_vnodecovered) {
				struct vnode *c = dp->v_mount->mnt_vnodecovered;
				vref(c);
				vrele(dp);
				dp = c;
			}
			if (dp == root) {
				vp = dp;
				vref(vp);
				err = 0;
			} else
				err = VOP(dp, lookup)(dp, &cn, &vp);
		} else if (cn.cn_namelen == 1 && cp[0] == '.') {
			vp = dp;
			vref(vp);
			err = 0;
		} else
			err = VOP(dp, lookup)(dp, &cn, &vp);

		if (err == ENOENT && last &&
		    (ndp->ni_op == CREATE || ndp->ni_op == RENAME)) {
			memcpy(ndp->ni_last, cp, cn.cn_namelen);
			ndp->ni_last[cn.cn_namelen] = 0;
			ndp->ni_cnd.cn_nameptr = ndp->ni_last;
			ndp->ni_cnd.cn_namelen = cn.cn_namelen;
			if (trailing)
				ndp->ni_flags |= TRAILINGSLASH;
			ndp->ni_dvp = dp;
			ndp->ni_vp = NULL;
			return 0;
		}
		if (err) {
			vrele(dp);
			return err;
		}
		vp = crossmounts(vp);

		if (vp->v_type == VLNK &&
		    (!last || (ndp->ni_flags & FOLLOW) || trailing)) {
			char link[MAXPATHLEN];
			struct iovec iov = { link, sizeof(link) - 1 };
			struct uio uio = { &iov, 1, 0, sizeof(link) - 1,
			    UIO_SYSSPACE, UIO_READ, p };
			size_t ll, rest;

			if (++ndp->ni_loopcnt > MAXSYMLINKS) {
				vrele(vp);
				vrele(dp);
				return ELOOP;
			}
			err = VOP(vp, readlink)(vp, &uio);
			vrele(vp);
			if (err) {
				vrele(dp);
				return err;
			}
			ll = sizeof(link) - 1 - uio.uio_resid;
			if (ll == 0) {
				vrele(dp);
				return ENOENT;
			}
			rest = strlen(next);
			if (ll + rest + 1 > sizeof(ndp->ni_buf)) {
				vrele(dp);
				return ENAMETOOLONG;
			}
			memmove(ndp->ni_buf + ll, next, rest + 1);
			memcpy(ndp->ni_buf, link, ll);
			cp = ndp->ni_buf;
			if (cp[0] == '/') {
				vrele(dp);
				dp = root;
				vref(dp);
			}
			continue;
		}

		if (last) {
			if (trailing && vp->v_type != VDIR) {
				vrele(vp);
				vrele(dp);
				return ENOTDIR;
			}
			memcpy(ndp->ni_last, cp, cn.cn_namelen);
			ndp->ni_last[cn.cn_namelen] = 0;
			ndp->ni_cnd.cn_nameptr = ndp->ni_last;
			ndp->ni_cnd.cn_namelen = cn.cn_namelen;
			if (wantparent)
				ndp->ni_dvp = dp;
			else
				vrele(dp);
			ndp->ni_vp = vp;
			return 0;
		}
		vrele(dp);
		dp = vp;
		cp = next;
	}
}

int
namei(struct nameidata *ndp)
{
	struct proc *p = ndp->ni_proc;
	size_t len = strlen(ndp->ni_dirp);
	int err, wantparent = (ndp->ni_flags & WANTPARENT) ||
	    ndp->ni_op != LOOKUP;

	if (len == 0)
		return ENOENT;
	if (len >= sizeof(ndp->ni_buf))
		return ENAMETOOLONG;
	memcpy(ndp->ni_buf, ndp->ni_dirp, len + 1);
	if (p && KTRPOINT(p, KTR_NAMEI))
		ktrnamei(p, ndp->ni_buf);
	if ((p->p_p->ps_flags & PS_PLEDGE) &&
	    (err = pledge_namei(p, ndp, ndp->ni_buf)) != 0)
		return err;
	if (p->p_p->ps_unveil == NULL || (ndp->ni_unveil & UNVEIL_BYPASS))
		return namei_walk(ndp, wantparent);

	if ((err = namei_walk(ndp, 1)) != 0)
		return err;
	if ((err = unveil_check(p, ndp)) != 0)
		nddone(ndp);
	else if (!wantparent) {
		vrele(ndp->ni_dvp);
		ndp->ni_dvp = NULL;
	}
	return err;
}
