/*
 * Shared file mappings.
 *
 * A file that is mapped MAP_SHARED has one set of pages (struct uvn, at
 * v_uvn) that every such mapping of it uses, in any process.  They are
 * copies of the file, made on the first touch, and what programs write
 * to them is newer than the file until it is written back:
 *
 *  - read(2), and every other read through vopw_read(), takes changed
 *    pages from here; write(2) and truncation update the pages.
 *  - msync(2), fsync(2), sync(2) and the end of the last mapping write
 *    changed pages back.  The "uvnflush" thread does the last, and
 *    writes when the pagedaemon wants memory: a file system may not be
 *    entered from either place.
 *
 * Page references: one is ours, one for each PTE.  A page only we hold
 * is mapped nowhere: it may be freed if it is clean, and only then may
 * writing it back make it clean (a writable PTE leaves no trace of a
 * later write).  A page is entered into a pmap read-only (PMAP_FCLEAN)
 * until its first write, which marks it changed here.
 *
 * Locks: everything in struct uvn but un_list is under the vnode's
 * v_mtx, a spinning leaf, and v_uvn is only followed under it.  Filling
 * a page holds the mount lock shared from the read to the insertion, and
 * whatever changes the file holds it exclusive until the pages are
 * updated, so a page never keeps an older version of the file.
 * uvn_lock (the list of all) comes before v_mtx.
 */
#include <sys/systm.h>
#include <sys/malloc.h>
#include <sys/proc.h>
#include <sys/rwlock.h>
#include <sys/uio.h>
#include <sys/vnode.h>
#include <machine/cpu.h>
#include <uvm/uvm_extern.h>
#include <uvm/uvm_vnode.h>

#define LEAF_PAGES	(PAGE_SIZE / sizeof(uint64_t))
#define UP_DIRTY	0x1UL		/* in a slot, beside the address */
#define UP_PA(s)	((s) & ~(uint64_t)PAGE_MASK)

struct uvn {
	TAILQ_ENTRY(uvn) un_list;	/* uvn_lock */
	u_int		 un_pass;	/* uvn_synclk: seen by this sync */
	struct vnode	*un_vp;		/* a reference */
	u_int		 un_maps;	/* map entries, and uvn_hold()s */
	int		 un_lost;	/* what is changed may be dropped */
	size_t		 un_npages, un_ndirty;
	size_t		 un_ntop;	/* leaves un_top has room for */
	uint64_t	**un_top;	/* leaves: address | UP_DIRTY, or 0 */
};

static TAILQ_HEAD(, uvn) uvn_all = TAILQ_HEAD_INITIALIZER(uvn_all);
static struct rwlock uvn_lock = RWLOCK_INITIALIZER("uvnlist");
static struct rwlock uvn_synclk = RWLOCK_INITIALIZER("uvnsync");
static u_int uvn_pass;
static int uvn_wanted, uvn_wantclean;	/* for the uvnflush thread */

static inline uint64_t *
uvn_slot(struct uvn *un, uint64_t idx)
{
	if (idx / LEAF_PAGES >= un->un_ntop ||
	    un->un_top[idx / LEAF_PAGES] == NULL)
		return NULL;
	return &un->un_top[idx / LEAF_PAGES][idx % LEAF_PAGES];
}

static void
uvn_destroy(struct uvn *un)
{
	rw_enter_write(&uvn_lock);
	TAILQ_REMOVE(&uvn_all, un, un_list);
	rw_exit_write(&uvn_lock);
	for (size_t t = 0; t < un->un_ntop; t++) {
		uint64_t *leaf = un->un_top[t];

		if (leaf == NULL)
			continue;
		for (size_t i = 0; i < LEAF_PAGES; i++)
			if (leaf[i] != 0)
				uvm_page_unref(UP_PA(leaf[i]));
		free(leaf, M_DEVBUF, PAGE_SIZE);
	}
	free(un->un_top, M_DEVBUF, un->un_ntop * sizeof(uint64_t *));
	vrele_deferred(un->un_vp);
	free(un, M_DEVBUF, sizeof(*un));
}

/* One more map entry of vp (the caller has a reference to vp). */
void
uvn_attach(struct vnode *vp)
{
	struct uvn *un = NULL;

	mtx_enter(&vp->v_mtx);
	if (vp->v_uvn == NULL) {
		mtx_leave(&vp->v_mtx);
		un = malloc(sizeof(*un), M_DEVBUF, M_WAITOK | M_ZERO);
		un->un_vp = vp;
		rw_enter_write(&uvn_lock);
		TAILQ_INSERT_TAIL(&uvn_all, un, un_list);
		rw_exit_write(&uvn_lock);
		vref(vp);
		mtx_enter(&vp->v_mtx);
		if (vp->v_uvn == NULL) {
			vp->v_uvn = un;
			un = NULL;
		}
	}
	vp->v_uvn->un_maps++;
	vp->v_uvn->un_lost = 0;
	mtx_leave(&vp->v_mtx);
	if (un != NULL)
		uvn_destroy(un);	/* another thread was first */
}

/* One fewer.  Under the address-space lock: no file system here. */
void
uvn_detach(struct vnode *vp)
{
	struct uvn *un;
	int gone = 0, flush = 0;

	mtx_enter(&vp->v_mtx);
	un = vp->v_uvn;
	KASSERT(un != NULL && un->un_maps > 0);
	if (--un->un_maps == 0) {
		if (un->un_ndirty == 0 || un->un_lost) {
			vp->v_uvn = NULL;
			gone = 1;
		} else
			flush = 1;
	}
	mtx_leave(&vp->v_mtx);
	if (gone)
		uvn_destroy(un);
	else if (flush) {
		__atomic_store_n(&uvn_wanted, 1, __ATOMIC_RELEASE);
		wakeup(&uvn_wanted);
	}
}

/*
 * The pages from off on that are here already, at most n, each with a
 * reference for the caller.  write: they are about to be changed.
 */
int
uvn_lookup(struct vnode *vp, off_t off, int n, int write, paddr_t *pas)
{
	struct uvn *un;
	uint64_t *s;
	int got = 0;

	mtx_enter(&vp->v_mtx);
	if ((un = vp->v_uvn) != NULL)
		for (; got < n; got++) {
			s = uvn_slot(un, (off >> PAGE_SHIFT) + got);
			if (s == NULL || *s == 0)
				break;
			if (write && !(*s & UP_DIRTY)) {
				*s |= UP_DIRTY;
				un->un_ndirty++;
			}
			pas[got] = UP_PA(*s);
			uvm_page_ref(pas[got]);
		}
	mtx_leave(&vp->v_mtx);
	return got;
}

int
uvn_changed(struct vnode *vp)
{
	int r;

	if (vp->v_uvn == NULL)
		return 0;
	mtx_enter(&vp->v_mtx);
	r = vp->v_uvn != NULL && vp->v_uvn->un_ndirty > 0;
	mtx_leave(&vp->v_mtx);
	return r;
}

/* Room for the page at off; may sleep. */
static void
uvn_prepare(struct vnode *vp, off_t off)
{
	uint64_t t = (off >> PAGE_SHIFT) / LEAF_PAGES;
	uint64_t *leaf = NULL, **top = NULL, **otop;
	size_t ntop = 0, on;
	struct uvn *un;

	for (;;) {
		size_t want = 0;

		mtx_enter(&vp->v_mtx);
		if ((un = vp->v_uvn) == NULL)
			break;
		if (t >= un->un_ntop) {
			if (top != NULL && t < ntop && un->un_ntop < ntop) {
				memcpy(top, un->un_top,
				    un->un_ntop * sizeof(*top));
				otop = un->un_top;
				on = un->un_ntop;
				un->un_top = top;
				un->un_ntop = ntop;
				top = otop;	/* to free */
				ntop = on;
			} else
				want = MAX(t + 1, MAX(un->un_ntop * 2, 8));
		}
		if (want == 0) {
			if (un->un_top[t] != NULL)
				break;
			if (leaf != NULL) {
				un->un_top[t] = leaf;
				leaf = NULL;
				break;
			}
		}
		mtx_leave(&vp->v_mtx);
		if (want != 0) {
			free(top, M_DEVBUF, ntop * sizeof(*top));
			ntop = want;
			top = malloc(ntop * sizeof(*top), M_DEVBUF,
			    M_WAITOK | M_ZERO);
		} else
			leaf = malloc(PAGE_SIZE, M_DEVBUF, M_WAITOK | M_ZERO);
	}
	mtx_leave(&vp->v_mtx);
	if (leaf != NULL)
		free(leaf, M_DEVBUF, PAGE_SIZE);
	if (top != NULL)
		free(top, M_DEVBUF, ntop * sizeof(*top));
}

/* The file system's own read or write, of kernel memory; it is locked. */
static int
uvn_io(int rw, struct vnode *vp, void *base, size_t len, off_t off,
    size_t *resid)
{
	struct iovec iov = { base, len };
	struct uio uio = { &iov, 1, off, len, UIO_SYSSPACE, rw, curproc };
	int err = rw == UIO_READ ? vp->v_op->vop_read(vp, &uio, 0) :
	    vp->v_op->vop_write(vp, &uio, 0);

	*resid = uio.uio_resid;
	return err;
}

/*
 * Read the page at off into the frame pa, which becomes ours, and more
 * after it, at most n in all, while memory is plentiful.  The mount lock
 * is held shared.  ENXIO: off is past the end of the file.
 */
int
uvn_fill(struct vnode *vp, off_t off, int n, paddr_t pa)
{
	extern size_t swap_lowat;
	struct vattr va;
	int err;

	if ((err = vp->v_op->vop_getattr(vp, &va)) == 0 && off >= va.va_size)
		err = ENXIO;
	if (err) {
		uvm_page_free_pa(pa);
		return err;
	}
	for (int i = 0; i < n && off < va.va_size; i++, off += PAGE_SIZE) {
		char *k;
		size_t resid;
		struct uvn *un;
		uint64_t *s;

		if (i > 0) {
			int empty;

			mtx_enter(&vp->v_mtx);
			un = vp->v_uvn;
			s = un ? uvn_slot(un, off >> PAGE_SHIFT) : NULL;
			empty = s != NULL && *s == 0;
			mtx_leave(&vp->v_mtx);
			if (!empty || uvm_page_nfree() < 2 * swap_lowat ||
			    (pa = uvm_pages_alloc(0, 0)) == 0)
				break;
		}
		k = (char *)PHYS_TO_DMAP(pa);
		if ((err = uvn_io(UIO_READ, vp, k, PAGE_SIZE, off,
		    &resid)) != 0) {
			uvm_page_free_pa(pa);
			return i > 0 ? 0 : err;
		}
		memset(k + (PAGE_SIZE - resid), 0, resid);
		mtx_enter(&vp->v_mtx);
		un = vp->v_uvn;
		s = un != NULL ? uvn_slot(un, off >> PAGE_SHIFT) : NULL;
		if (s != NULL && *s == 0) {
			*s = pa;
			un->un_npages++;
			pa = 0;
		}
		mtx_leave(&vp->v_mtx);
		if (pa != 0)
			uvm_page_free_pa(pa);	/* another fault's is there */
	}
	return 0;
}

/*
 * vm_fault's part: a page for off from the file.  pa is a frame of the
 * caller's to use.  Afterwards uvn_lookup() finds the page, unless the
 * pagedaemon was faster.
 */
int
uvn_pagein(struct vnode *vp, off_t off, int n, paddr_t pa)
{
	uvn_prepare(vp, off);
	return vopw_pagein(vp, off, n, pa);
}

/*
 * The first changed page in [off, off + len), with a reference; *doff is
 * where it starts.  0 if there is none.
 */
static paddr_t
uvn_next_dirty(struct vnode *vp, off_t off, size_t len, off_t *doff)
{
	uint64_t idx = off >> PAGE_SHIFT, end;
	paddr_t pa = 0;
	struct uvn *un;

	end = ((uint64_t)off + len + PAGE_MASK) >> PAGE_SHIFT;
	mtx_enter(&vp->v_mtx);
	if ((un = vp->v_uvn) != NULL && un->un_ndirty > 0)
		while (idx < end && idx / LEAF_PAGES < un->un_ntop) {
			uint64_t *s = uvn_slot(un, idx);

			if (s == NULL) {
				idx = (idx / LEAF_PAGES + 1) * LEAF_PAGES;
				continue;
			}
			if (*s & UP_DIRTY) {
				pa = UP_PA(*s);
				uvm_page_ref(pa);
				*doff = (off_t)(idx << PAGE_SHIFT);
				break;
			}
			idx++;
		}
	mtx_leave(&vp->v_mtx);
	return pa;
}

/* vop_read() of a file with a uvn; the mount lock is held shared. */
int
uvn_read(struct vnode *vp, struct uio *uio, int ioflag)
{
	struct vattr va;
	int err = 0;

	if (uio->uio_offset < 0 || (err = vp->v_op->vop_getattr(vp, &va)) != 0)
		return err ? err : EINVAL;
	while (err == 0 && uio->uio_resid > 0 &&
	    uio->uio_offset < va.va_size) {
		off_t off = uio->uio_offset, doff;
		size_t resid = MIN((off_t)uio->uio_resid, va.va_size - off);
		paddr_t pa = uvn_next_dirty(vp, off, resid, &doff);
		size_t n, left, o;

		if (pa == 0)
			return vp->v_op->vop_read(vp, uio, ioflag);
		if (doff > off) {
			/* the file up to there */
			n = doff - off;
			resid = uio->uio_resid;
			uio->uio_resid = n;
			err = vp->v_op->vop_read(vp, uio, ioflag);
			left = uio->uio_resid;
			uio->uio_resid = resid - (n - left);
			if (err || left) {
				uvm_page_unref(pa);
				break;
			}
			off = doff;
		}
		o = off - doff;
		n = MIN(PAGE_SIZE - o, uio->uio_resid);
		n = MIN((off_t)n, va.va_size - off);
		err = uiomove((char *)PHYS_TO_DMAP(pa) + o, n, uio);
		uvm_page_unref(pa);
	}
	return err;
}

/* [off, off + len) of the file was written; the mount is ours. */
void
uvn_wrote(struct vnode *vp, off_t off, size_t len)
{
	while (len > 0) {
		size_t o = off & PAGE_MASK, n = MIN(PAGE_SIZE - o, len), resid;
		paddr_t pa;

		if (uvn_lookup(vp, off - o, 1, 0, &pa) == 1) {
			uvn_io(UIO_READ, vp, (char *)PHYS_TO_DMAP(pa) + o, n,
			    off, &resid);
			uvm_page_unref(pa);
		}
		off += n;
		len -= n;
	}
}

/* The file now ends at size; the mount is ours. */
void
uvn_truncated(struct vnode *vp, off_t size)
{
	uint64_t idx = size >> PAGE_SHIFT;
	size_t o = size & PAGE_MASK;

	/*
	 * Pages past the end stay, for those who have them mapped, but as
	 * zeros: that is what they are if the file grows again.
	 */
	for (;; idx++, o = 0) {
		struct uvn *un;
		uint64_t *s;

		mtx_enter(&vp->v_mtx);
		if ((un = vp->v_uvn) == NULL ||
		    idx / LEAF_PAGES >= un->un_ntop) {
			mtx_leave(&vp->v_mtx);
			return;
		}
		if ((s = uvn_slot(un, idx)) == NULL)
			idx = (idx / LEAF_PAGES + 1) * LEAF_PAGES - 1;
		else if (*s != 0)
			memset((char *)PHYS_TO_DMAP(UP_PA(*s)) + o, 0,
			    PAGE_SIZE - o);
		mtx_leave(&vp->v_mtx);
	}
}

/*
 * Write changed pages in [from, to) back; the mount is ours.  buf is a
 * page to work with.  Only what differs from the file is written: a page
 * that stays mapped writable counts as changed for good.
 */
int
uvn_flush(struct vnode *vp, off_t from, off_t to, char *buf)
{
	struct vattr va;
	off_t off;
	int err, ret = 0;

	if ((err = vp->v_op->vop_getattr(vp, &va)) != 0)
		return err;
	while (from < to) {
		paddr_t pa = uvn_next_dirty(vp, from, to - from, &off);
		char *k = (char *)PHYS_TO_DMAP(pa);
		int cleared = 0;
		size_t n, resid;
		struct uvn *un;
		uint64_t *s;

		if (pa == 0)
			break;
		from = off + PAGE_SIZE;
		/* two references: ours here and the uvn's, so no PTE's */
		mtx_enter(&vp->v_mtx);
		if ((un = vp->v_uvn) != NULL &&
		    (s = uvn_slot(un, off >> PAGE_SHIFT)) != NULL &&
		    UP_PA(*s) == pa && (*s & UP_DIRTY) &&
		    __atomic_load_n(&PHYS_TO_VM_PAGE(pa)->refs,
		    __ATOMIC_ACQUIRE) == 2) {
			*s &= ~UP_DIRTY;
			un->un_ndirty--;
			cleared = 1;
		}
		mtx_leave(&vp->v_mtx);
		err = 0;
		if (off < va.va_size) {
			n = MIN((off_t)PAGE_SIZE, va.va_size - off);
			err = uvn_io(UIO_READ, vp, buf, n, off, &resid);
			if (err || resid || memcmp(buf, k, n) != 0) {
				memcpy(buf, k, n);
				err = uvn_io(UIO_WRITE, vp, buf, n, off,
				    &resid);
				if (err == 0 && resid)
					err = EIO;
			}
		}
		if (err) {
			ret = err;
			mtx_enter(&vp->v_mtx);
			if (cleared && (un = vp->v_uvn) != NULL &&
			    (s = uvn_slot(un, off >> PAGE_SHIFT)) != NULL &&
			    UP_PA(*s) == pa && !(*s & UP_DIRTY)) {
				*s |= UP_DIRTY;
				un->un_ndirty++;
			}
			mtx_leave(&vp->v_mtx);
		}
		uvm_page_unref(pa);
	}
	return ret;
}

/*
 * Memory is short: free pages nobody has mapped, up to want.  Changed
 * ones are for the uvnflush thread.  Returns how many went.
 */
size_t
uvn_reclaim(size_t want)
{
	struct uvn *un;
	size_t freed = 0;
	int dirty = 0;

	rw_enter_read(&uvn_lock);	/* no uvn is freed meanwhile */
	TAILQ_FOREACH(un, &uvn_all, un_list) {
		struct mutex *m = &un->un_vp->v_mtx;

		for (size_t t = 0; freed < want; t++) {
			uint64_t *leaf;

			mtx_enter(m);
			if (t >= un->un_ntop || un->un_npages == 0) {
				mtx_leave(m);
				break;
			}
			leaf = un->un_top[t];
			for (size_t i = 0; leaf && i < LEAF_PAGES; i++) {
				if (leaf[i] == 0 || __atomic_load_n(
				    &PHYS_TO_VM_PAGE(UP_PA(leaf[i]))->refs,
				    __ATOMIC_ACQUIRE) != 1)
					continue;
				if (leaf[i] & UP_DIRTY) {
					dirty = 1;
					continue;
				}
				uvm_page_unref(leaf[i]);
				leaf[i] = 0;
				un->un_npages--;
				freed++;
			}
			mtx_leave(m);
		}
	}
	rw_exit_read(&uvn_lock);
	if (dirty) {
		__atomic_store_n(&uvn_wantclean, 1, __ATOMIC_RELAXED);
		__atomic_store_n(&uvn_wanted, 1, __ATOMIC_RELEASE);
		wakeup(&uvn_wanted);
	}
	return freed;
}

/*
 * Write back the files of mp, or of every mount (NULL).  unmapped: only
 * those that are mapped nowhere any more.
 */
static void
uvn_sync_some(struct mount *mp, int unmapped)
{
	char *buf = malloc(PAGE_SIZE, M_TEMP, M_WAITOK);
	struct uvn *un;
	u_int pass;

	rw_enter_write(&uvn_synclk);
	pass = ++uvn_pass;
	for (;;) {
		struct vnode *vp = NULL;

		rw_enter_read(&uvn_lock);
		TAILQ_FOREACH(un, &uvn_all, un_list) {
			if (un->un_pass == pass ||
			    (mp != NULL && un->un_vp->v_mount != mp))
				continue;
			un->un_pass = pass;
			/* a hold: the uvn, and its vnode, stay */
			mtx_enter(&un->un_vp->v_mtx);
			if (un->un_vp->v_uvn == un && un->un_ndirty > 0 &&
			    (!unmapped || un->un_maps == 0)) {
				un->un_maps++;
				vp = un->un_vp;
			}
			mtx_leave(&un->un_vp->v_mtx);
			if (vp != NULL)
				break;
		}
		rw_exit_read(&uvn_lock);
		if (vp == NULL)
			break;
		int err = vopw_flushpages(vp, 0, INT64_MAX, buf);
		mtx_enter(&vp->v_mtx);
		if (vp->v_uvn->un_maps == 1 && err != 0)
			vp->v_uvn->un_lost = 1;	/* nobody left to tell */
		mtx_leave(&vp->v_mtx);
		if (err != 0 && err != ENOENT)
			printf("uvnflush: a mapped file's changes were not "
			    "written: error %d\n", err);
		uvn_detach(vp);
	}
	rw_exit_write(&uvn_synclk);
	free(buf, M_TEMP, PAGE_SIZE);
}

void
uvn_sync(struct mount *mp)
{
	uvn_sync_some(mp, 0);
}

static void
uvn_thread(void *arg)
{
	for (;;) {
		if (!__atomic_exchange_n(&uvn_wanted, 0, __ATOMIC_ACQ_REL)) {
			tsleep(&uvn_wanted, 0, "uvnflush", hz);
			continue;
		}
		uvn_sync_some(NULL, !__atomic_exchange_n(&uvn_wantclean, 0,
		    __ATOMIC_ACQ_REL));
	}
}

void
uvn_init(void)
{
	kthread_create(uvn_thread, NULL, "uvnflush");
}
