/*
 * tmpfs: everything in RAM.  Used for the root file system (populated
 * from the boot ramdisk) and for /tmp.  File data lives in a sparse
 * array of physical pages reached through the DMAP.
 */
#include <sys/systm.h>
#include <sys/malloc.h>
#include <sys/proc.h>
#include <sys/vnode.h>
#include <sys/uio.h>
#include <sys/dirent.h>
#include <sys/stat.h>
#include <sys/poll.h>
#include <sys/queue.h>
#include <machine/bootinfo.h>
#include <machine/cpu.h>
#include <uvm/uvm_page.h>

struct tmpnode;

struct tmpdirent {
	TAILQ_ENTRY(tmpdirent)	td_list;
	struct tmpnode		*td_node;
	uint8_t			 td_namelen;
	char			 td_name[];
};

struct tmpnode {
	enum vtype	 tn_type;
	mode_t		 tn_mode;
	uid_t		 tn_uid;
	gid_t		 tn_gid;
	nlink_t		 tn_nlink;
	ino_t		 tn_ino;
	off_t		 tn_size;
	u_int		 tn_flags;
	dev_t		 tn_rdev;
	struct timespec	 tn_atime, tn_mtime, tn_ctime;
	struct vnode	*tn_vnode;
	struct mount	*tn_mount;
	union {
		struct {
			TAILQ_HEAD(, tmpdirent) entries;
			struct tmpnode *parent;
			int nentries;
		} dir;
		struct {
			paddr_t	*pages;
			size_t	 npages;	/* slots in pages[] */
			size_t	 nused;		/* ... that hold a page */
		} reg;
		char	*link;
	} tn_u;
};

struct tmpmount {
	ino_t		 tm_nextino;
	struct tmpnode	*tm_root;
	size_t		 tm_pages;
	dev_t		 tm_dev;
};

static const struct vops tmpfs_vops;
extern const struct vops spec_vops;		/* devices on tmpfs */
static dev_t tmpfs_nextdev = 0x100;

static struct tmpnode *
node_alloc(struct mount *mp, enum vtype type, mode_t mode, uid_t uid,
    gid_t gid)
{
	struct tmpmount *tm = mp->mnt_data;
	struct tmpnode *tn = malloc(sizeof(*tn), M_DEVBUF, M_WAITOK | M_ZERO);

	tn->tn_type = type;
	tn->tn_mode = mode & ALLPERMS;
	tn->tn_uid = uid;
	tn->tn_gid = gid;
	tn->tn_ino = tm->tm_nextino++;
	tn->tn_mount = mp;
	vfs_timestamp(&tn->tn_ctime);
	tn->tn_atime = tn->tn_mtime = tn->tn_ctime;
	if (type == VDIR)
		TAILQ_INIT(&tn->tn_u.dir.entries);
	return tn;
}

static void
reg_truncate(struct tmpnode *tn, off_t len)
{
	size_t keep = howmany(len, PAGE_SIZE);

	for (size_t i = keep; i < tn->tn_u.reg.npages; i++)
		if (tn->tn_u.reg.pages[i]) {
			uvm_page_free_pa(tn->tn_u.reg.pages[i]);
			tn->tn_u.reg.pages[i] = 0;
			tn->tn_u.reg.nused--;
		}
	/* zero the tail of the last kept page */
	if (len % PAGE_SIZE && keep > 0 && keep <= tn->tn_u.reg.npages &&
	    tn->tn_u.reg.pages[keep - 1]) {
		size_t off = len % PAGE_SIZE;
		memset((char *)PHYS_TO_DMAP(tn->tn_u.reg.pages[keep - 1]) + off,
		    0, PAGE_SIZE - off);
	}
	tn->tn_size = len;
}

static void
node_free(struct tmpnode *tn)
{
	if (tn->tn_type == VREG) {
		reg_truncate(tn, 0);
		free(tn->tn_u.reg.pages, M_DEVBUF, 0);
	} else if (tn->tn_type == VLNK)
		free(tn->tn_u.link, M_DEVBUF, 0);
	free(tn, M_DEVBUF, sizeof(*tn));
}

/*
 * The node's vnode, made on first use.  Lookups run in parallel (shared
 * mount lock): tn_vnode is set and referenced under mnt_vmtx, and the
 * vnode is allocated outside it (that can sleep).
 */
static struct vnode *
node_vget(struct tmpnode *tn)
{
	struct mutex *m = &tn->tn_mount->mnt_vmtx;
	struct vnode *vp, *nvp;

	mtx_enter(m);
	if ((vp = tn->tn_vnode) != NULL) {
		vref(vp);
		mtx_leave(m);
		return vp;
	}
	mtx_leave(m);
	nvp = vnalloc(tn->tn_type,
	    (tn->tn_type == VCHR || tn->tn_type == VBLK) ? &spec_vops :
	    &tmpfs_vops, tn, tn->tn_mount);
	nvp->v_rdev = tn->tn_rdev;
	mtx_enter(m);
	if ((vp = tn->tn_vnode) != NULL) {	/* another lookup won */
		vref(vp);
		mtx_leave(m);
		free(nvp, M_DEVBUF, sizeof(*nvp));
		return vp;
	}
	tn->tn_vnode = nvp;
	mtx_leave(m);
	return nvp;
}

#define VTON(vp)	((struct tmpnode *)(vp)->v_data)

static struct tmpdirent *
dir_find(struct tmpnode *dn, struct componentname *cn)
{
	struct tmpdirent *de;

	TAILQ_FOREACH(de, &dn->tn_u.dir.entries, td_list)
		if (de->td_namelen == cn->cn_namelen &&
		    memcmp(de->td_name, cn->cn_nameptr, cn->cn_namelen) == 0)
			return de;
	return NULL;
}

static void
dir_add(struct tmpnode *dn, struct componentname *cn, struct tmpnode *tn)
{
	struct tmpdirent *de = malloc(sizeof(*de) + cn->cn_namelen + 1,
	    M_DEVBUF, M_WAITOK);

	de->td_node = tn;
	de->td_namelen = (uint8_t)cn->cn_namelen;
	memcpy(de->td_name, cn->cn_nameptr, cn->cn_namelen);
	de->td_name[cn->cn_namelen] = 0;
	TAILQ_INSERT_TAIL(&dn->tn_u.dir.entries, de, td_list);
	dn->tn_u.dir.nentries++;
	dn->tn_size = dn->tn_u.dir.nentries * 32;
	vfs_timestamp(&dn->tn_mtime);
	dn->tn_ctime = dn->tn_mtime;
}

static void
dir_del(struct tmpnode *dn, struct tmpdirent *de)
{
	TAILQ_REMOVE(&dn->tn_u.dir.entries, de, td_list);
	dn->tn_u.dir.nentries--;
	dn->tn_size = dn->tn_u.dir.nentries * 32;
	vfs_timestamp(&dn->tn_mtime);
	dn->tn_ctime = dn->tn_mtime;
	free(de, M_DEVBUF, 0);
}

static int
tmpfs_lookup(struct vnode *dvp, struct componentname *cn, struct vnode **vpp)
{
	struct tmpnode *dn = VTON(dvp), *tn;
	struct tmpdirent *de;

	if (cn->cn_namelen == 2 && cn->cn_nameptr[0] == '.' &&
	    cn->cn_nameptr[1] == '.') {
		tn = dn->tn_u.dir.parent ? dn->tn_u.dir.parent : dn;
		*vpp = node_vget(tn);
		return 0;
	}
	if ((de = dir_find(dn, cn)) == NULL)
		return ENOENT;
	*vpp = node_vget(de->td_node);
	return 0;
}

static int
tmpfs_create(struct vnode *dvp, struct componentname *cn, struct vattr *va,
    struct vnode **vpp)
{
	struct tmpnode *dn = VTON(dvp), *tn;
	struct proc *p = curproc;

	if (dn->tn_nlink == 0)
		return ENOENT;
	if (dir_find(dn, cn))
		return EEXIST;
	tn = node_alloc(dvp->v_mount, va->va_type, va->va_mode,
	    p->p_ucred->cr_uid, dn->tn_gid);
	tn->tn_rdev = va->va_rdev == (dev_t)VNOVAL ? 0 : va->va_rdev;
	if (va->va_type == VDIR) {
		tn->tn_u.dir.parent = dn;
		tn->tn_nlink = 2;
		dn->tn_nlink++;
	} else
		tn->tn_nlink = 1;
	dir_add(dn, cn, tn);
	*vpp = node_vget(tn);
	return 0;
}

static int
tmpfs_symlink(struct vnode *dvp, struct componentname *cn, struct vattr *va,
    const char *target, struct vnode **vpp)
{
	struct vattr lva = *va;
	struct vnode *vp;
	size_t n = strlen(target);
	int err;

	lva.va_type = VLNK;
	if ((err = tmpfs_create(dvp, cn, &lva, &vp)) != 0)
		return err;
	VTON(vp)->tn_u.link = malloc(n + 1, M_DEVBUF, M_WAITOK);
	memcpy(VTON(vp)->tn_u.link, target, n + 1);
	VTON(vp)->tn_size = n;
	*vpp = vp;
	return 0;
}

static int
tmpfs_remove(struct vnode *dvp, struct componentname *cn, struct vnode *vp)
{
	struct tmpnode *dn = VTON(dvp);
	struct tmpdirent *de = dir_find(dn, cn);

	if (de == NULL)
		return ENOENT;
	if (de->td_node->tn_type == VDIR)
		return EISDIR;
	de->td_node->tn_nlink--;
	vfs_timestamp(&de->td_node->tn_ctime);
	dir_del(dn, de);
	return 0;
}

static int
tmpfs_rmdir(struct vnode *dvp, struct componentname *cn, struct vnode *vp)
{
	struct tmpnode *dn = VTON(dvp), *tn = VTON(vp);
	struct tmpdirent *de = dir_find(dn, cn);

	if (de == NULL)
		return ENOENT;
	if (tn->tn_type != VDIR)
		return ENOTDIR;
	if (tn->tn_u.dir.nentries)
		return ENOTEMPTY;
	if (vp->v_flag & VROOT || vp->v_mountedhere)
		return EBUSY;
	tn->tn_nlink = 0;
	dn->tn_nlink--;
	dir_del(dn, de);
	return 0;
}

static int
tmpfs_link(struct vnode *dvp, struct componentname *cn, struct vnode *vp)
{
	struct tmpnode *dn = VTON(dvp), *tn = VTON(vp);

	if (vp->v_mount != dvp->v_mount)
		return EXDEV;
	if (tn->tn_type == VDIR)
		return EPERM;
	if (dir_find(dn, cn))
		return EEXIST;
	tn->tn_nlink++;
	vfs_timestamp(&tn->tn_ctime);
	dir_add(dn, cn, tn);
	return 0;
}

static int
is_ancestor(struct tmpnode *a, struct tmpnode *d)
{
	for (; d; d = d->tn_u.dir.parent) {
		if (d == a)
			return 1;
		if (d->tn_u.dir.parent == d)
			break;
	}
	return 0;
}

static int
tmpfs_rename(struct vnode *fdvp, struct componentname *fcn, struct vnode *fvp,
    struct vnode *tdvp, struct componentname *tcn, struct vnode *tvp)
{
	struct tmpnode *fdn = VTON(fdvp), *tdn = VTON(tdvp), *fn = VTON(fvp);
	struct tmpdirent *fde = dir_find(fdn, fcn), *tde;
	int err;

	if (fdvp->v_mount != tdvp->v_mount)
		return EXDEV;
	if (fde == NULL || fde->td_node != fn)
		return ENOENT;
	if (fn->tn_type == VDIR && is_ancestor(fn, tdn))
		return EINVAL;
	if ((tde = dir_find(tdn, tcn)) != NULL) {
		struct tmpnode *tn = tde->td_node;
		if (tn == fn)
			return 0;
		if (tn->tn_type == VDIR) {
			if (fn->tn_type != VDIR)
				return EISDIR;
			if (tn->tn_u.dir.nentries)
				return ENOTEMPTY;
			if ((err = tmpfs_rmdir(tdvp, tcn, tvp)) != 0)
				return err;
		} else {
			if (fn->tn_type == VDIR)
				return ENOTDIR;
			tmpfs_remove(tdvp, tcn, tvp);
		}
	}
	dir_add(tdn, tcn, fn);
	fde = dir_find(fdn, fcn);	/* list may have changed */
	dir_del(fdn, fde);
	if (fn->tn_type == VDIR && fdn != tdn) {
		fn->tn_u.dir.parent = tdn;
		fdn->tn_nlink--;
		tdn->tn_nlink++;
	}
	vfs_timestamp(&fn->tn_ctime);
	return 0;
}

static int
tmpfs_readlink(struct vnode *vp, struct uio *uio)
{
	struct tmpnode *tn = VTON(vp);

	if (tn->tn_type != VLNK)
		return EINVAL;
	return uiomove(tn->tn_u.link, MIN((size_t)tn->tn_size, uio->uio_resid),
	    uio);
}

static int
tmpfs_read(struct vnode *vp, struct uio *uio, int ioflag)
{
	struct tmpnode *tn = VTON(vp);
	static const char zero[256];
	int err = 0;

	if (tn->tn_type == VDIR)
		return EISDIR;
	if (tn->tn_type != VREG)
		return EOPNOTSUPP;
	if (uio->uio_offset < 0)
		return EINVAL;
	while (uio->uio_resid > 0 && uio->uio_offset < tn->tn_size) {
		size_t pg = uio->uio_offset / PAGE_SIZE;
		size_t off = uio->uio_offset % PAGE_SIZE;
		size_t n = MIN(PAGE_SIZE - off, uio->uio_resid);
		n = MIN(n, (size_t)(tn->tn_size - uio->uio_offset));
		if (pg < tn->tn_u.reg.npages && tn->tn_u.reg.pages[pg])
			err = uiomove((char *)PHYS_TO_DMAP(
			    tn->tn_u.reg.pages[pg]) + off, n, uio);
		else
			err = uiomove((void *)zero, MIN(n, sizeof(zero)), uio);
		if (err)
			break;
	}
	return err;
}

static int
tmpfs_write(struct vnode *vp, struct uio *uio, int ioflag)
{
	struct tmpnode *tn = VTON(vp);
	int err = 0;

	if (tn->tn_type != VREG)
		return EISDIR;
	if (ioflag & IO_APPEND)
		uio->uio_offset = tn->tn_size;
	if (uio->uio_offset < 0)
		return EINVAL;
	while (uio->uio_resid > 0) {
		size_t pg = uio->uio_offset / PAGE_SIZE;
		size_t off = uio->uio_offset % PAGE_SIZE;
		size_t n = MIN(PAGE_SIZE - off, uio->uio_resid);

		if (pg >= tn->tn_u.reg.npages) {
			size_t nn = MAX(16, tn->tn_u.reg.npages * 2);
			while (nn <= pg)
				nn *= 2;
			paddr_t *np = malloc(nn * sizeof(paddr_t), M_DEVBUF,
			    M_WAITOK | M_ZERO);
			if (tn->tn_u.reg.pages)
				memcpy(np, tn->tn_u.reg.pages,
				    tn->tn_u.reg.npages * sizeof(paddr_t));
			free(tn->tn_u.reg.pages, M_DEVBUF, 0);
			tn->tn_u.reg.pages = np;
			tn->tn_u.reg.npages = nn;
		}
		if (tn->tn_u.reg.pages[pg] == 0) {
			paddr_t pa = uvm_pages_alloc(0, UVM_ZERO);
			if (pa == 0)
				return ENOSPC;
			tn->tn_u.reg.pages[pg] = pa;
			tn->tn_u.reg.nused++;
		}
		err = uiomove((char *)PHYS_TO_DMAP(tn->tn_u.reg.pages[pg]) +
		    off, n, uio);
		if (err)
			break;
		if (uio->uio_offset > tn->tn_size)
			tn->tn_size = uio->uio_offset;
	}
	vfs_timestamp(&tn->tn_mtime);
	tn->tn_ctime = tn->tn_mtime;
	return err;
}

static int
tmpfs_getattr(struct vnode *vp, struct vattr *va)
{
	struct tmpnode *tn = VTON(vp);
	struct tmpmount *tm = tn->tn_mount->mnt_data;

	memset(va, 0, sizeof(*va));
	va->va_type = tn->tn_type;
	va->va_mode = tn->tn_mode;
	va->va_nlink = tn->tn_nlink;
	va->va_uid = tn->tn_uid;
	va->va_gid = tn->tn_gid;
	va->va_fsid = tm->tm_dev;
	va->va_fileid = tn->tn_ino;
	va->va_size = tn->tn_size;
	va->va_blocksize = PAGE_SIZE;
	va->va_atime = tn->tn_atime;
	va->va_mtime = tn->tn_mtime;
	va->va_ctime = tn->tn_ctime;
	va->va_rdev = tn->tn_rdev;
	va->va_flags = tn->tn_flags;
	if (tn->tn_type == VREG)
		va->va_bytes = tn->tn_u.reg.nused * PAGE_SIZE;
	return 0;
}

static int
tmpfs_setattr(struct vnode *vp, struct vattr *va)
{
	struct tmpnode *tn = VTON(vp);

	if (va->va_mode != (mode_t)VNOVAL)
		tn->tn_mode = va->va_mode & ALLPERMS;
	if (va->va_uid != (uid_t)VNOVAL)
		tn->tn_uid = va->va_uid;
	if (va->va_gid != (gid_t)VNOVAL)
		tn->tn_gid = va->va_gid;
	if (va->va_size != VNOVAL) {
		if (tn->tn_type == VDIR)
			return EISDIR;
		if (tn->tn_type == VREG)
			reg_truncate(tn, va->va_size);
		vfs_timestamp(&tn->tn_mtime);
	}
	if (va->va_atime.tv_nsec != VNOVAL)
		tn->tn_atime = va->va_atime;
	if (va->va_mtime.tv_nsec != VNOVAL)
		tn->tn_mtime = va->va_mtime;
	if (va->va_flags != (u_int)VNOVAL)
		tn->tn_flags = va->va_flags;
	vfs_timestamp(&tn->tn_ctime);
	return 0;
}

static int
emit(struct uio *uio, ino_t ino, int type, const char *name, size_t len,
    off_t nextoff)
{
	struct dirent d;
	size_t rec = DIRENT_RECSIZE(len);

	if (rec > uio->uio_resid)
		return -1;
	memset(&d, 0, rec);
	d.d_fileno = ino;
	d.d_off = nextoff;
	d.d_reclen = (uint16_t)rec;
	d.d_type = (uint8_t)type;
	d.d_namlen = (uint8_t)len;
	memcpy(d.d_name, name, len);
	off_t save = uio->uio_offset;
	int err = uiomove(&d, rec, uio);
	uio->uio_offset = save;		/* offsets are entry cookies */
	return err;
}

static int
vtype_to_dt(enum vtype t)
{
	switch (t) {
	case VREG: return DT_REG;
	case VDIR: return DT_DIR;
	case VLNK: return DT_LNK;
	case VCHR: return DT_CHR;
	case VBLK: return DT_BLK;
	case VFIFO: return DT_FIFO;
	case VSOCK: return DT_SOCK;
	default: return DT_UNKNOWN;
	}
}

static int
tmpfs_readdir(struct vnode *vp, struct uio *uio, int *eofp)
{
	struct tmpnode *dn = VTON(vp);
	struct tmpdirent *de;
	off_t idx = uio->uio_offset, i = 2;
	int r;

	if (dn->tn_type != VDIR)
		return ENOTDIR;
	*eofp = 0;
	if (idx == 0) {
		if ((r = emit(uio, dn->tn_ino, DT_DIR, ".", 1, 1)) != 0)
			return r < 0 ? 0 : r;
		uio->uio_offset = ++idx;
	}
	if (idx == 1) {
		struct tmpnode *pn = dn->tn_u.dir.parent ?
		    dn->tn_u.dir.parent : dn;
		if ((r = emit(uio, pn->tn_ino, DT_DIR, "..", 2, 2)) != 0)
			return r < 0 ? 0 : r;
		uio->uio_offset = ++idx;
	}
	TAILQ_FOREACH(de, &dn->tn_u.dir.entries, td_list) {
		if (i++ < idx)
			continue;
		r = emit(uio, de->td_node->tn_ino,
		    vtype_to_dt(de->td_node->tn_type), de->td_name,
		    de->td_namelen, idx + 1);
		if (r)
			return r < 0 ? 0 : r;
		uio->uio_offset = ++idx;
	}
	*eofp = 1;
	return 0;
}

static int
tmpfs_open(struct vnode *vp, int mode, struct proc *p)
{
	return 0;
}

static int
tmpfs_close(struct vnode *vp, int fflag, struct proc *p)
{
	return 0;
}

static int
tmpfs_poll(struct vnode *vp, int events, struct proc *p)
{
	return events & (POLLIN | POLLOUT | POLLRDNORM | POLLWRNORM);
}

static int
tmpfs_fsync(struct vnode *vp)
{
	return 0;
}

static void
tmpfs_inactive(struct vnode *vp)
{
	struct tmpnode *tn = VTON(vp);
	struct mutex *m = &vp->v_mount->mnt_vmtx;

	/*
	 * A node without links is out of every directory: nothing can find
	 * it again, so it needs no file system lock to go.
	 */
	mtx_enter(m);
	if (tn->tn_nlink == 0 && vp->v_usecount == 0 && vp->v_holdcnt == 1) {
		tn->tn_vnode = NULL;
		mtx_leave(m);
		node_free(tn);
		free(vp, M_DEVBUF, sizeof(*vp));
		return;
	}
	vp->v_holdcnt--;	/* otherwise the vnode stays with the node */
	mtx_leave(m);
}

/* vrele, under mnt_vmtx: nothing to free */
static int
tmpfs_keep(struct vnode *vp)
{
	return VTON(vp)->tn_nlink != 0;
}

static const struct vops tmpfs_vops = {
	.vop_lookup = tmpfs_lookup,
	.vop_create = tmpfs_create,
	.vop_remove = tmpfs_remove,
	.vop_rmdir = tmpfs_rmdir,
	.vop_link = tmpfs_link,
	.vop_rename = tmpfs_rename,
	.vop_symlink = tmpfs_symlink,
	.vop_readlink = tmpfs_readlink,
	.vop_read = tmpfs_read,
	.vop_write = tmpfs_write,
	.vop_getattr = tmpfs_getattr,
	.vop_setattr = tmpfs_setattr,
	.vop_readdir = tmpfs_readdir,
	.vop_open = tmpfs_open,
	.vop_close = tmpfs_close,
	.vop_poll = tmpfs_poll,
	.vop_fsync = tmpfs_fsync,
	.vop_inactive = tmpfs_inactive,
	.vop_keep = tmpfs_keep,
};

/* Device nodes on tmpfs get spec_vops but need tmpfs attributes. */
int
tmpfs_spec_getattr(struct vnode *vp, struct vattr *va)
{
	return tmpfs_getattr(vp, va);
}

int
tmpfs_spec_setattr(struct vnode *vp, struct vattr *va)
{
	return tmpfs_setattr(vp, va);
}

void
tmpfs_spec_inactive(struct vnode *vp)
{
	tmpfs_inactive(vp);
}

struct mount *
tmpfs_mount(const char *from, mode_t rootmode)
{
	struct mount *mp = malloc(sizeof(*mp), M_DEVBUF, M_WAITOK | M_ZERO);
	struct tmpmount *tm = malloc(sizeof(*tm), M_DEVBUF, M_WAITOK | M_ZERO);

	mount_init(mp);
	tm->tm_nextino = 2;
	tm->tm_dev = tmpfs_nextdev++;
	mp->mnt_data = tm;
	mp->mnt_type = "tmpfs";
	mp->mnt_dev = tm->tm_dev;
	strlcpy(mp->mnt_from, from, sizeof(mp->mnt_from));
	tm->tm_root = node_alloc(mp, VDIR, rootmode, 0, 0);
	tm->tm_root->tn_nlink = 2;
	mp->mnt_root = node_vget(tm->tm_root);
	return mp;
}
