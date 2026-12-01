/* Vnode lifecycle and generic helpers. */
#include <sys/systm.h>
#include <sys/malloc.h>
#include <sys/proc.h>
#include <sys/vnode.h>
#include <sys/uio.h>
#include <sys/stat.h>
#include <sys/unistd.h>
#include <machine/cpu.h>

struct vnode	*rootvnode;
struct mntlist	 mountlist = TAILQ_HEAD_INITIALIZER(mountlist);

struct vnode *
vnalloc(enum vtype type, const struct vops *ops, void *data, struct mount *mp)
{
	struct vnode *vp = malloc(sizeof(*vp), M_DEVBUF, M_WAITOK | M_ZERO);

	vp->v_type = type;
	vp->v_op = ops;
	vp->v_data = data;
	vp->v_mount = mp;
	vp->v_usecount = 1;
	LIST_INIT(&vp->v_advlocks);
	return vp;
}

void
vref(struct vnode *vp)
{
	vp->v_usecount++;
}

void
vrele(struct vnode *vp)
{
	if (vp == NULL)
		return;
	KASSERT(vp->v_usecount > 0);
	if (--vp->v_usecount > 0)
		return;
	if (vp->v_op->vop_inactive)
		vp->v_op->vop_inactive(vp);	/* fs frees or caches it */
}

mode_t
vttoif(enum vtype t)
{
	switch (t) {
	case VREG: return S_IFREG;
	case VDIR: return S_IFDIR;
	case VBLK: return S_IFBLK;
	case VCHR: return S_IFCHR;
	case VLNK: return S_IFLNK;
	case VSOCK: return S_IFSOCK;
	case VFIFO: return S_IFIFO;
	default: return 0;
	}
}

void
vfs_timestamp(struct timespec *ts)
{
	extern struct timespec boottime_ts;
	uint64_t ns = nsecuptime();

	ts->tv_sec = boottime_ts.tv_sec + ns / 1000000000ULL;
	ts->tv_nsec = ns % 1000000000ULL;
}

int
vn_stat(struct vnode *vp, struct stat *sb)
{
	struct vattr va;
	int err;

	memset(&va, 0, sizeof(va));
	if ((err = VOP(vp, getattr)(vp, &va)) != 0)
		return err;
	memset(sb, 0, sizeof(*sb));
	sb->st_dev = (dev_t)va.va_fsid;
	sb->st_ino = va.va_fileid;
	sb->st_mode = (va.va_mode & ALLPERMS) | vttoif(va.va_type);
	sb->st_nlink = va.va_nlink;
	sb->st_uid = va.va_uid;
	sb->st_gid = va.va_gid;
	sb->st_rdev = (dev_t)va.va_rdev;
	sb->st_size = va.va_size;
	sb->st_atim = va.va_atime;
	sb->st_mtim = va.va_mtime;
	sb->st_ctim = va.va_ctime;
	sb->st_blksize = va.va_blocksize ? va.va_blocksize : PAGE_SIZE;
	sb->st_blocks = (va.va_bytes ? va.va_bytes : va.va_size + 511) / 512;
	sb->st_flags = va.va_flags;
	return 0;
}

/* POSIX permission check: mode is R_OK|W_OK|X_OK. */
int
vn_access(struct vnode *vp, int mode, struct ucred *cr)
{
	struct vattr va;
	mode_t m = 0;
	int err;

	if ((err = VOP(vp, getattr)(vp, &va)) != 0)
		return err;
	if (cr->cr_uid == 0) {
		/* root: execute needs at least one x bit (or a directory) */
		if ((mode & X_OK) && va.va_type != VDIR &&
		    !(va.va_mode & (S_IXUSR | S_IXGRP | S_IXOTH)))
			return EACCES;
		return 0;
	}
	if (cr->cr_uid == va.va_uid) {
		if (mode & R_OK) m |= S_IRUSR;
		if (mode & W_OK) m |= S_IWUSR;
		if (mode & X_OK) m |= S_IXUSR;
	} else {
		int ingroup = cr->cr_gid == va.va_gid;
		for (int i = 0; i < cr->cr_ngroups && !ingroup; i++)
			ingroup = cr->cr_groups[i] == va.va_gid;
		if (ingroup) {
			if (mode & R_OK) m |= S_IRGRP;
			if (mode & W_OK) m |= S_IWGRP;
			if (mode & X_OK) m |= S_IXGRP;
		} else {
			if (mode & R_OK) m |= S_IROTH;
			if (mode & W_OK) m |= S_IWOTH;
			if (mode & X_OK) m |= S_IXOTH;
		}
	}
	return (va.va_mode & m) == m ? 0 : EACCES;
}

/* Kernel-buffer read/write of a vnode. */
int
vn_rdwr(int rw, struct vnode *vp, void *base, size_t len, off_t off,
    size_t *resid)
{
	struct iovec iov = { base, len };
	struct uio uio = { &iov, 1, off, len, UIO_SYSSPACE, rw, curproc };
	int err;

	err = rw == UIO_READ ? VOP(vp, read)(vp, &uio, 0) :
	    VOP(vp, write)(vp, &uio, 0);
	if (resid)
		*resid = uio.uio_resid;
	else if (err == 0 && uio.uio_resid)
		err = EIO;
	return err;
}

int
vfs_mount(struct vnode *covered, struct mount *mp)
{
	if (covered) {
		if (covered->v_mountedhere)
			return EBUSY;
		if (covered->v_type != VDIR)
			return ENOTDIR;
		vref(covered);
		covered->v_mountedhere = mp;
	}
	mp->mnt_vnodecovered = covered;
	mp->mnt_root->v_flag |= VROOT;
	TAILQ_INSERT_TAIL(&mountlist, mp, mnt_list);
	return 0;
}

/* ---- uio ---- */

int
uiomove(void *cp, size_t n, struct uio *uio)
{
	int err = 0;

	while (n > 0 && uio->uio_resid > 0) {
		struct iovec *iov = uio->uio_iov;
		size_t cnt = iov->iov_len;

		if (cnt == 0) {
			uio->uio_iov++;
			uio->uio_iovcnt--;
			KASSERT(uio->uio_iovcnt >= 0);
			continue;
		}
		if (cnt > n)
			cnt = n;
		if (uio->uio_segflg == UIO_USERSPACE)
			err = uio->uio_rw == UIO_READ ?
			    copyout(cp, iov->iov_base, cnt) :
			    copyin(iov->iov_base, cp, cnt);
		else if (uio->uio_rw == UIO_READ)
			memmove(iov->iov_base, cp, cnt);
		else
			memmove(cp, iov->iov_base, cnt);
		if (err)
			return err;
		iov->iov_base = (char *)iov->iov_base + cnt;
		iov->iov_len -= cnt;
		uio->uio_resid -= cnt;
		uio->uio_offset += cnt;
		cp = (char *)cp + cnt;
		n -= cnt;
	}
	return 0;
}
