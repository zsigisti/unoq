/* Vnode lifecycle and generic helpers. */
#include <sys/systm.h>
#include <sys/malloc.h>
#include <sys/proc.h>
#include <sys/vnode.h>
#include <sys/uio.h>
#include <sys/stat.h>
#include <sys/unistd.h>
#include <sys/rwlock.h>
#include <sys/event.h>
#include <machine/cpu.h>

struct vnode	*rootvnode;
struct rwlock	 vn_klock = RWLOCK_INITIALIZER("vnklist");
struct mntlist	 mountlist = TAILQ_HEAD_INITIALIZER(mountlist);
struct srwlock	 vfs_mountlock = SRWLOCK_INITIALIZER("mountlist");

void
mount_init(struct mount *mp)
{
	srw_init(&mp->mnt_lock, "mntlk");
	mtx_init(&mp->mnt_vmtx, IPL_HIGH);
}

static struct mutex *
vmtx(struct vnode *vp)
{
	return vp->v_mount ? &vp->v_mount->mnt_vmtx : &vp->v_mtx;
}

struct vnode *
vnalloc(enum vtype type, const struct vops *ops, void *data, struct mount *mp)
{
	struct vnode *vp = malloc(sizeof(*vp), M_DEVBUF, M_WAITOK | M_ZERO);

	vp->v_type = type;
	vp->v_op = ops;
	vp->v_data = data;
	vp->v_mount = mp;
	vp->v_usecount = 1;
	mtx_init(&vp->v_mtx, IPL_HIGH);
	klist_init_rwlock(&vp->v_klist, type == VFIFO ? &fifo_lock : &vn_klock);
	LIST_INIT(&vp->v_advlocks);
	return vp;
}

void
vref(struct vnode *vp)
{
	__atomic_add_fetch(&vp->v_usecount, 1, __ATOMIC_RELAXED);
}

/*
 * The last reference goes under mnt_vmtx, where a file system's cache
 * lookup takes a first reference again, and pins the vnode (v_holdcnt)
 * for the file system's inactive.  Inactive runs unlocked: it takes the
 * mount lock itself when it has something to write or free, rechecks
 * v_usecount (a lookup may have taken the vnode again), and ends with
 * vinact_done unless it freed the vnode.  A thread that holds a mount
 * lock hands its last references to the vrele thread instead: inactive
 * may need that lock exclusively.
 *
 * Mostly there is nothing to write or free, and vop_keep says so: then the
 * count just goes to 0, whatever locks are held.
 */
void
vrele(struct vnode *vp)
{
	struct mutex *m;
	u_int c;

	if (vp == NULL)
		return;
	c = __atomic_load_n(&vp->v_usecount, __ATOMIC_RELAXED);
	while (c > 1)
		if (__atomic_compare_exchange_n(&vp->v_usecount, &c, c - 1, 0,
		    __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
			return;
	m = vmtx(vp);
	if (vp->v_op->vop_keep) {
		mtx_enter(m);
		/*
		 * Acquire: whoever dropped the reference before ours may have
		 * removed the file, without this mutex.  Seeing their count but
		 * not their link count would keep a removed file for good.
		 */
		c = __atomic_load_n(&vp->v_usecount, __ATOMIC_ACQUIRE);
		if (c == 1 && vp->v_op->vop_keep(vp) &&
		    __atomic_compare_exchange_n(&vp->v_usecount, &c, 0, 0,
		    __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
			mtx_leave(m);
			return;
		}
		mtx_leave(m);
	}
	if (vfs_fslocked()) {
		vrele_deferred(vp);
		return;
	}
	mtx_enter(m);
	c = __atomic_sub_fetch(&vp->v_usecount, 1, __ATOMIC_ACQ_REL);
	KASSERT(c != (u_int)-1);
	if (c > 0) {
		mtx_leave(m);
		return;
	}
	vp->v_holdcnt++;
	mtx_leave(m);
	if (vp->v_op->vop_inactive)
		vp->v_op->vop_inactive(vp);	/* fs frees or caches it */
	else
		vinact_done(vp);
}

void
vinact_done(struct vnode *vp)
{
	struct mutex *m = vmtx(vp);

	mtx_enter(m);
	KASSERT(vp->v_holdcnt > 0);
	vp->v_holdcnt--;
	mtx_leave(m);
}

/*
 * vrele for callers that hold locks a file system lock must not be
 * taken under (an address-space lock: a write(2) holds its file
 * system's lock and faults): a last reference is handed to a thread.
 */
static struct vnode **vrele_q;
static int vrele_qn, vrele_qmax;
static struct mutex vrele_mtx = MUTEX_INITIALIZER_FLAGS(IPL_HIGH, "vreleq", 0);

static void
vrele_thread(void *arg)
{
	for (;;) {
		struct vnode *vp = NULL;

		mtx_enter(&vrele_mtx);
		while (vrele_qn == 0)
			msleep(&vrele_q, &vrele_mtx, 0, "vreleq", 0);
		vp = vrele_q[--vrele_qn];
		mtx_leave(&vrele_mtx);
		vrele(vp);
	}
}

void
vrele_deferred(struct vnode *vp)
{
	u_int c = __atomic_load_n(&vp->v_usecount, __ATOMIC_RELAXED);

	/* not the last reference: drop it here */
	while (c > 1)
		if (__atomic_compare_exchange_n(&vp->v_usecount, &c, c - 1, 0,
		    __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
			return;
	mtx_enter(&vrele_mtx);
	while (vrele_qn == vrele_qmax) {
		/* grow: allocate unlocked (the allocation may sleep) */
		int nmax = vrele_qmax ? vrele_qmax * 2 : 64;
		struct vnode **nq;

		mtx_leave(&vrele_mtx);
		nq = malloc(nmax * sizeof(*nq), M_DEVBUF, M_WAITOK);
		mtx_enter(&vrele_mtx);
		if (nmax > vrele_qmax) {
			struct vnode **oq = vrele_q;
			if (vrele_qn)
				memcpy(nq, oq, vrele_qn * sizeof(*nq));
			vrele_q = nq;
			vrele_qmax = nmax;
			nq = oq;
		}
		mtx_leave(&vrele_mtx);
		free(nq, M_DEVBUF, 0);
		mtx_enter(&vrele_mtx);
	}
	vrele_q[vrele_qn++] = vp;
	wakeup(&vrele_q);
	mtx_leave(&vrele_mtx);
}

void
vrele_init(void)
{
	kthread_create(vrele_thread, NULL, "vrele");
}

/* open for writing: not while it runs somewhere (ETXTBSY) */
int
vn_write_get(struct vnode *vp)
{
	int err = 0;

	mtx_enter(&vp->v_mtx);
	if (vp->v_textcount > 0)
		err = ETXTBSY;
	else
		vp->v_writecount++;
	mtx_leave(&vp->v_mtx);
	return err;
}

void
vn_write_put(struct vnode *vp)
{
	mtx_enter(&vp->v_mtx);
	KASSERT(vp->v_writecount > 0);
	vp->v_writecount--;
	mtx_leave(&vp->v_mtx);
}

/* run (map as text): not while it is open for writing (ETXTBSY) */
int
vn_text_get(struct vnode *vp)
{
	int err = 0;

	mtx_enter(&vp->v_mtx);
	if (vp->v_writecount > 0)
		err = ETXTBSY;
	else
		vp->v_textcount++;
	mtx_leave(&vp->v_mtx);
	return err;
}

void
vn_text_put(struct vnode *vp)
{
	mtx_enter(&vp->v_mtx);
	KASSERT(vp->v_textcount > 0);
	vp->v_textcount--;
	mtx_leave(&vp->v_mtx);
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
	int64_t ns = nsecrealtime();

	ts->tv_sec = ns / 1000000000LL;
	ts->tv_nsec = ns % 1000000000LL;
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

	/* every step of every path: root may search any directory */
	if (cr->cr_uid == 0 && mode == X_OK && vp->v_type == VDIR)
		return 0;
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
	srw_enter(&vfs_mountlock);
	if (covered) {
		if (covered->v_mountedhere) {
			srw_exit(&vfs_mountlock);
			return EBUSY;
		}
		if (covered->v_type != VDIR) {
			srw_exit(&vfs_mountlock);
			return ENOTDIR;
		}
		vref(covered);
		covered->v_mountedhere = mp;
	}
	mp->mnt_vnodecovered = covered;
	mp->mnt_root->v_flag |= VROOT;
	TAILQ_INSERT_TAIL(&mountlist, mp, mnt_list);
	srw_exit(&vfs_mountlock);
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
