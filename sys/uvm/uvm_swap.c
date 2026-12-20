/*
 * Swap: one swap area (a file or a block device, used through its
 * vnode), the pagedaemon that moves private anonymous pages there, and
 * swapctl(2) in OpenBSD's ABI.
 *
 * A swapped-out page is an invalid PTE (bit 0 clear) holding SWP_MARK and
 * its slot number in the address bits; the MMU ignores everything in an
 * invalid descriptor.  uvm_fault() brings it back (uvm_swap_in).
 *
 * The pagedaemon wakes when free memory drops below swap_lowat and works
 * until swap_hiwat is free again.  It walks the processes' private map
 * entries with a clock: a resident page with the Access Flag set gets it
 * cleared (the next touch takes an access-flag fault, which uvm_fault
 * answers by setting it again); a page whose flag is still clear on the
 * next pass is written out.  Only pages mapped exactly once (refs == 1)
 * qualify: copy-on-write sharing, MAP_SHARED and SysV shm stay resident.
 *
 * An eviction makes the PTE a swap marker and flushes the TLB first, so
 * nothing can write the page while it is copied out; the slot stays
 * "busy" until the write finished, and a fault on a busy slot waits.
 * The process may exit or unmap meanwhile: freeing a busy slot only marks
 * it, and the write's end frees it.
 *
 * Locking: the slot tables (map, busy, refs, dead, used, hint) are under
 * swap_slk, a spinlock, since fork, unmap and faults reach them under
 * their address-space lock only.  The pagedaemon holds no giant lock while
 * it scans: it takes each address-space lock with vm_trylock (a busy one
 * is skipped: its holder may be waiting for this very memory), and the
 * giant lock only for the writes to the swap vnode.  The read side
 * (uvm_swap_in) runs from a fault that holds both locks.
 */
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/malloc.h>
#include <sys/vnode.h>
#include <sys/uio.h>
#include <sys/fcntl.h>
#include <sys/stat.h>
#include <machine/cpu.h>
#include <machine/cpufunc.h>
#include <machine/pmap.h>
#include <uvm/uvm_extern.h>
#include <uvm/uvm_page.h>
#include <sys/conf.h>
#include <uvm/uvm_swap.h>

/* OpenBSD's swapctl(2) commands and struct swapent */
#define SWAP_ON		1
#define SWAP_OFF	2
#define SWAP_NSWAP	3
#define SWAP_STATS	4
#define SWAP_CTL	5
#define SWF_INUSE	0x00000001
#define SWF_ENABLE	0x00000002
struct swapent {
	dev_t	se_dev;
	int	se_flags;
	int	se_nblks;		/* DEV_BSIZE (512-byte) blocks */
	int	se_inuse;
	int	se_priority;
	char	se_path[MAXPATHLEN];
};

int	vn_open(struct proc *, int, const char *, int, mode_t, struct vnode **);

static struct vnode	*swap_vp;
static char		 swap_path[MAXPATHLEN];
static uint32_t		 swap_nslots, swap_used;
static uint8_t		*swap_map;	/* 1 bit per slot: in use */
static uint8_t		*swap_busy;	/* 1 bit per slot: being written */
static uint16_t		*swap_refs;	/* pages (fork) sharing each slot */
static uint8_t		*swap_dead;	/* freed while busy: free at the end */
static uint32_t		 swap_hint;
static struct spinlock	 swap_slk;
static int		 swap_draining;	/* swapoff: no new evictions */

size_t	swap_lowat, swap_hiwat;		/* pages; set by uvm_swap_init */
int	pagedaemon_chan, uvm_freewait;
uint64_t swap_pageouts, swap_pageins, swap_drops;

#define BIT(m, i)	((m)[(i) >> 3] & (1 << ((i) & 7)))
#define SET(m, i)	((m)[(i) >> 3] |= (1 << ((i) & 7)))
#define CLR(m, i)	((m)[(i) >> 3] &= ~(1 << ((i) & 7)))

int
uvm_swap_enabled(void)
{
	return swap_vp != NULL;
}

static int
slot_alloc(uint32_t *slotp)
{
	int err = ENOMEM;

	spin_lock(&swap_slk);
	for (uint32_t n = 0; n < swap_nslots; n++) {
		uint32_t i = (swap_hint + n) % swap_nslots;
		if (!BIT(swap_map, i)) {
			SET(swap_map, i);
			SET(swap_busy, i);	/* the caller writes it now */
			swap_refs[i] = 1;
			swap_used++;
			swap_hint = i + 1;
			*slotp = i;
			err = 0;
			break;
		}
	}
	spin_unlock(&swap_slk);
	return err;
}

/* fork: another address space now points at this slot too */
void
uvm_swap_ref(uint32_t slot)
{
	spin_lock(&swap_slk);
	if (slot < swap_nslots && BIT(swap_map, slot))
		swap_refs[slot]++;
	spin_unlock(&swap_slk);
}

/* a slot's data is no longer needed (page swapped in, unmapped, exit) */
void
uvm_swap_free(uint32_t slot)
{
	spin_lock(&swap_slk);
	if (slot >= swap_nslots || !BIT(swap_map, slot) ||
	    --swap_refs[slot] > 0) {
		spin_unlock(&swap_slk);
		return;
	}
	if (BIT(swap_busy, slot))
		SET(swap_dead, slot);	/* the writer frees it */
	else {
		CLR(swap_map, slot);
		swap_used--;
	}
	spin_unlock(&swap_slk);
}

/* the write of a slot ended: free it if it died meanwhile, or on error */
static void
slot_written(uint32_t slot, int failed)
{
	spin_lock(&swap_slk);
	CLR(swap_busy, slot);
	if (failed || BIT(swap_dead, slot)) {
		CLR(swap_dead, slot);
		CLR(swap_map, slot);
		swap_refs[slot] = 0;
		swap_used--;
	}
	spin_unlock(&swap_slk);
	wakeup(&swap_busy[slot >> 3]);
}

static int
slot_busy(uint32_t slot)
{
	int b;

	spin_lock(&swap_slk);
	b = slot < swap_nslots && BIT(swap_busy, slot);
	spin_unlock(&swap_slk);
	return b;
}

static int
slot_io(int rw, uint32_t slot, paddr_t pa)
{
	/*
	 * Two half-page transfers: the I/O path mallocs a buffer of the
	 * transfer size plus a header, and a whole page would need two
	 * contiguous frames, which fragmented memory under swap lacks.
	 */
	for (int h = 0; h < 2; h++) {
		size_t resid;
		int err = vn_rdwr(rw, swap_vp,
		    (char *)PHYS_TO_DMAP(pa) + h * (PAGE_SIZE / 2),
		    PAGE_SIZE / 2,
		    (off_t)slot * PAGE_SIZE + h * (PAGE_SIZE / 2), &resid);
		if (err || resid)
			return err ? err : EIO;
	}
	return 0;
}

/*
 * Fault on a swap marker: read the page back into a new frame and map
 * it.  Returns 0 when the access may simply be retried (also when the
 * PTE changed while we slept).
 */
int
uvm_swap_in(struct vmspace *vm, vaddr_t va, struct vm_map_entry *e,
    uint64_t marker)
{
	uint32_t slot = SWP_SLOT(marker);
	uint64_t *pte;
	paddr_t npa;
	int err;

	KASSERT(KERNEL_LOCKED());
	VM_ASSERT_LOCKED(vm);
	while (slot_busy(slot))
		tsleep(&swap_busy[slot >> 3], 0, "swapbusy", hz / 10);
	pte = pmap_pte_raw(vm->vm_pmap, va);
	if (pte == NULL || *pte != marker)
		return 0;
	u_int gen = vm->vm_gen;
	if ((npa = uvm_fault_page_alloc(vm, 0)) == 0)
		return ENOMEM;
	pte = pmap_pte_raw(vm->vm_pmap, va);
	if (vm->vm_gen != gen || pte == NULL || *pte != marker) {
		uvm_page_free_pa(npa);
		return 0;
	}
	if ((err = slot_io(UIO_READ, slot, npa)) != 0) {
		uvm_page_free_pa(npa);
		printf("swap: read of slot %u failed (%d)\n", slot, err);
		return EIO;
	}
	pte = pmap_pte_raw(vm->vm_pmap, va);
	if (pte == NULL || *pte != marker) {
		uvm_page_free_pa(npa);
		return 0;
	}
	*pte = 0;		/* pmap_enter counts it resident again */
	pmap_enter(vm->vm_pmap, va, npa, e->e_prot, 0);
	vm->vm_rss++;
	uvm_swap_free(slot);
	swap_pageins++;
	return 0;
}

/*
 * One page out: returns 1 if it went to swap.  Called with the address-
 * space lock held (not the giant lock); both are juggled around the write:
 * the PTE is a swap marker before the lock is dropped, so nothing can
 * write the page meanwhile, and a fault on it waits for the busy slot.
 */
static int
evict(struct vmspace *vm, vaddr_t va, uint64_t *pte)
{
	paddr_t pa = *pte & ATTR_ADDR_MASK;
	uint64_t marker;
	uint32_t slot;
	int err, depth;

	if (slot_alloc(&slot) != 0)
		return 0;
	marker = SWP_MARK | ((uint64_t)slot << SWP_SHIFT);
	*pte = marker;
	dsb_ish();
	pmap_tlb_flush_va(vm->vm_pmap, va);
	vm->vm_pmap->pm_resident--;
	vm->vm_rss--;
	depth = vm_lock_release_all(vm);
	KERNEL_LOCK();
	err = slot_io(UIO_WRITE, slot, pa);	/* may sleep */
	KERNEL_UNLOCK();
	if (err) {
		printf("swap: write of slot %u failed (%d)\n", slot, err);
		/* keep the data: put the page back if the PTE still waits */
		vm_lock_reacquire(vm, depth);
		uint64_t *p = pmap_pte_raw(vm->vm_pmap, va);
		if (p && *p == marker) {
			*p = 0;
			pmap_enter(vm->vm_pmap, va, pa, PROT_READ, 0);
			vm->vm_rss++;
		} else
			uvm_page_unref(pa);
		slot_written(slot, 1);
		return 0;
	}
	slot_written(slot, 0);
	vm_lock_reacquire(vm, depth);
	uvm_page_unref(pa);
	__atomic_add_fetch(&swap_pageouts, 1, __ATOMIC_RELAXED);
	return 1;
}

/* Unmap a clean file page; returns 1 if that freed its frame. */
static size_t
drop_clean(struct vmspace *vm, vaddr_t va, uint64_t *pte,
    struct vm_page *pg)
{
	paddr_t pa = *pte & ATTR_ADDR_MASK;
	int last = pg->refs == 1;

	*pte = 0;
	dsb_ish();
	pmap_tlb_flush_va(vm->vm_pmap, va);
	vm->vm_pmap->pm_resident--;
	vm->vm_rss--;
	uvm_page_unref(pa);
	__atomic_add_fetch(&swap_drops, 1, __ATOMIC_RELAXED);
	return last;
}

/*
 * One clock pass over one address space: clear the Access Flag of
 * recently used pages, evict the ones not used since the last pass.
 * Returns pages freed; stops early once enough memory is free.
 */
static size_t
scan_vmspace(struct vmspace *vm)
{
	struct vm_map_entry *e;
	size_t freed = 0;
	u_int gen = vm->vm_gen;
	int cleared = 0;

	TAILQ_FOREACH(e, &vm->vm_entries, e_list) {
		if (e->e_flags & (ME_SHARED | ME_SIGCODE | ME_GUARD))
			continue;
		for (vaddr_t va = e->e_start; va < e->e_end; va += PAGE_SIZE) {
			/*
			 * Flush the cleared flags in one go and let the
			 * process (it waits for our lock) run every 256 pages.
			 */
			if (((va >> PAGE_SHIFT) & 255) == 0) {
				if (cleared) {
					dsb_ish();
					pmap_tlb_flush_asid(vm->vm_pmap);
					cleared = 0;
				}
				int d = vm_lock_release_all(vm);
				yield();
				vm_lock_reacquire(vm, d);
				if (vm->vm_gen != gen)
					goto out;
			}
			uint64_t *pte = pmap_pte_raw(vm->vm_pmap, va);
			if (pte == NULL) {
				/* no table: skip to the next 2 MiB */
				va = (va | L2_OFFSET);
				continue;
			}
			if (!(*pte & 1))
				continue;
			struct vm_page *pg = PHYS_TO_VM_PAGE(*pte &
			    ATTR_ADDR_MASK);
			/*
			 * A page still equal to its file is dropped, not
			 * swapped: the next touch reads it back (shared text
			 * after fork too; the frame goes with its last user).
			 */
			if (pg != NULL && (*pte & ATTR_SW_FCLEAN) && e->e_vp) {
				if (*pte & ATTR_AF) {
					*pte &= ~ATTR_AF;
					cleared = 1;
					continue;
				}
				freed += drop_clean(vm, va, pte, pg);
				if (uvm_page_nfree() >= swap_hiwat)
					goto out;
				continue;
			}
			if (pg == NULL || pg->refs != 1 || (*pte & ATTR_SW_COW))
				continue;
			if (!uvm_swap_enabled() || swap_used >= swap_nslots)
				continue;	/* anon pages need swap space */
			if (*pte & ATTR_AF) {
				*pte &= ~ATTR_AF;	/* second chance */
				cleared = 1;
				continue;
			}
			freed += evict(vm, va, pte);
			if (uvm_page_nfree() >= swap_hiwat)
				goto out;
			if (vm->vm_gen != gen)	/* map changed while we slept */
				goto out;
		}
	}
	goto out;
out:
	if (cleared) {
		dsb_ish();
		pmap_tlb_flush_asid(vm->vm_pmap);
	}
	return freed;
}

static void
pagedaemon(void *arg)
{
	for (;;) {
		/* clean file pages can go even without swap space */
		if (swap_draining || uvm_page_nfree() >= swap_lowat) {
			wakeup(&uvm_freewait);
			tsleep(&pagedaemon_chan, 0, "pgdaemon", hz);
			continue;
		}
		size_t freed = 0;
		/*
		 * Take a reference on every address space first: scanning
		 * sleeps on swap I/O, and processes come and go meanwhile.
		 * The references keep the vmspaces (not the processes) alive.
		 * allprocess is under the giant lock.
		 */
		struct vmspace *vms[128];
		int nvm = 0;
		struct process *pr;
		KERNEL_LOCK();
		LIST_FOREACH(pr, &allprocess, ps_list) {
			if (pr->ps_vmspace == NULL || nvm == (int)nitems(vms) ||
			    (pr->ps_flags & (PS_SYSTEM | PS_EXITING | PS_ZOMBIE)))
				continue;
			__atomic_add_fetch(&pr->ps_vmspace->vm_refs, 1,
			    __ATOMIC_RELAXED);
			vms[nvm++] = pr->ps_vmspace;
		}
		KERNEL_UNLOCK();
		/* two passes: the first one may only clear Access Flags */
		for (int pass = 0; pass < 2; pass++)
			for (int i = 0; i < nvm; i++) {
				if (uvm_page_nfree() >= swap_hiwat)
					break;
				if (!vm_trylock(vms[i]))
					continue;
				freed += scan_vmspace(vms[i]);
				vm_unlock(vms[i]);
			}
		KERNEL_LOCK();		/* see uvmspace_fork */
		for (int i = 0; i < nvm; i++)
			uvmspace_free(vms[i]);
		KERNEL_UNLOCK();
		wakeup(&uvm_freewait);
		if (freed == 0)
			tsleep(&pagedaemon_chan, 0, "pgnone", hz / 4);
	}
}

void
uvm_swap_init(void)
{
	size_t total, nfree;

	uvm_page_stats(&total, &nfree);
	swap_lowat = MAX(total / 32, 512);
	swap_hiwat = swap_lowat * 2;
	kthread_create(pagedaemon, NULL, "pagedaemon");
}

static int
swap_on(struct proc *p, const char *upath)
{
	struct vattr va;
	struct vnode *vp;
	char *path = malloc(MAXPATHLEN, M_TEMP, M_WAITOK);
	int err;

	if (swap_vp != NULL) {
		free(path, M_TEMP, MAXPATHLEN);
		return EBUSY;		/* one swap area */
	}
	if ((err = copyinstr(upath, path, MAXPATHLEN, NULL)) == 0)
		err = vn_open(p, AT_FDCWD, path, FREAD | FWRITE, 0, &vp);
	if (err) {
		free(path, M_TEMP, MAXPATHLEN);
		return err;
	}
	if (vp->v_type != VREG && vp->v_type != VBLK && vp->v_type != VCHR) {
		vrele(vp);
		free(path, M_TEMP, MAXPATHLEN);
		return ENOTBLK;
	}
	uint64_t size = 0;
	if (vp->v_type == VREG && VOP(vp, getattr)(vp, &va) == 0)
		size = va.va_size;
	else if (vp->v_type != VREG) {
		/* a disk partition: its size from the driver */
		const struct bdevsw *bd = bdevsw_lookup(vp->v_rdev);
		if (bd && bd->d_size) {
			int64_t blks = bd->d_size(vp->v_rdev);
			size = blks > 0 ? (uint64_t)blks * 512 : 0;
		}
	}
	if (size < 16 * PAGE_SIZE) {
		vrele(vp);
		free(path, M_TEMP, MAXPATHLEN);
		return EINVAL;
	}
	swap_nslots = size / PAGE_SIZE;
	swap_map = malloc(howmany(swap_nslots, 8), M_DEVBUF, M_WAITOK | M_ZERO);
	swap_busy = malloc(howmany(swap_nslots, 8), M_DEVBUF, M_WAITOK | M_ZERO);
	swap_dead = malloc(howmany(swap_nslots, 8), M_DEVBUF, M_WAITOK | M_ZERO);
	swap_refs = malloc(swap_nslots * sizeof(uint16_t), M_DEVBUF,
	    M_WAITOK | M_ZERO);
	swap_used = 0;
	strlcpy(swap_path, path, sizeof(swap_path));
	free(path, M_TEMP, MAXPATHLEN);
	swap_vp = vp;		/* keeps our reference */
	printf("swap: %s, %u MiB\n", swap_path,
	    (unsigned)(swap_nslots / (1048576 / PAGE_SIZE)));
	wakeup(&pagedaemon_chan);
	return 0;
}

/* swapoff: read every swapped page of every address space back in */
static int
swap_drain(void)
{
	struct vmspace *vms[128];
	int nvm = 0, err = 0;
	struct process *pr;

	LIST_FOREACH(pr, &allprocess, ps_list) {
		if (pr->ps_vmspace == NULL || nvm == (int)nitems(vms) ||
		    (pr->ps_flags & (PS_SYSTEM | PS_EXITING | PS_ZOMBIE)))
			continue;
		__atomic_add_fetch(&pr->ps_vmspace->vm_refs, 1,
		    __ATOMIC_RELAXED);
		vms[nvm++] = pr->ps_vmspace;
	}
	for (int i = 0; i < nvm && err == 0; i++) {
		struct vmspace *vm = vms[i];
		struct vm_map_entry *e;
		vm_lock(vm);
	again:
		TAILQ_FOREACH(e, &vm->vm_entries, e_list) {
			for (vaddr_t va = e->e_start; va < e->e_end;
			    va += PAGE_SIZE) {
				u_int g0 = vm->vm_gen;
				if (((va >> PAGE_SHIFT) & 255) == 0) {
					yield();
					if (vm->vm_gen != g0)
						goto again;
				}
				uint64_t *pte = pmap_pte_raw(vm->vm_pmap, va);
				if (pte == NULL) {
					va |= L2_OFFSET;
					continue;
				}
				if (!IS_SWP(*pte))
					continue;
				u_int gen = vm->vm_gen;
				if ((err = uvm_swap_in(vm, va, e, *pte)) != 0)
					break;
				if (vm->vm_gen != gen)
					goto again;
			}
			if (err)
				break;
		}
		vm_unlock(vm);
	}
	for (int i = 0; i < nvm; i++)
		uvmspace_free(vms[i]);
	return err;
}

int
sys_swapctl(struct proc *p, uint64_t *args, register_t *retval)
{
	int cmd = (int)args[0], misc = (int)args[2];
	void *arg = (void *)args[1];
	int err;

	switch (cmd) {
	case SWAP_NSWAP:
		retval[0] = swap_vp != NULL;
		return 0;
	case SWAP_STATS: {
		struct swapent se;
		if (misc < 1 || swap_vp == NULL) {
			retval[0] = 0;
			return 0;
		}
		memset(&se, 0, sizeof(se));
		se.se_dev = swap_vp->v_rdev;
		se.se_flags = SWF_INUSE | SWF_ENABLE;
		se.se_nblks = swap_nslots * (PAGE_SIZE / 512);
		se.se_inuse = swap_used * (PAGE_SIZE / 512);
		strlcpy(se.se_path, swap_path, sizeof(se.se_path));
		if ((err = copyout(&se, arg, sizeof(se))) != 0)
			return err;
		retval[0] = 1;
		return 0;
	}
	case SWAP_ON:
		if ((err = suser(p)) != 0)
			return err;
		return swap_on(p, arg);
	case SWAP_OFF:
		if ((err = suser(p)) != 0)
			return err;
		if (swap_vp == NULL)
			return ENXIO;
		swap_draining = 1;
		for (int t = 0; t < 50 && swap_used; t++) {
			if ((err = swap_drain()) != 0)
				break;
			if (swap_used)
				tsleep(&swap_busy, 0, "swapoff", hz / 10);
		}
		if (err || swap_used) {
			swap_draining = 0;
			return err ? err : EBUSY;
		}
		swap_draining = 0;
		vrele(swap_vp);
		swap_vp = NULL;
		free(swap_map, M_DEVBUF, 0);
		free(swap_busy, M_DEVBUF, 0);
		free(swap_dead, M_DEVBUF, 0);
		free(swap_refs, M_DEVBUF, 0);
		swap_nslots = 0;
		return 0;
	case SWAP_CTL:
		return 0;		/* one area: priorities don't matter */
	}
	return EINVAL;
}

/* vm.uvmexp: swap size and use in pages (0 when swap is off) */
void
uvm_swap_counts(int *total, int *used)
{
	spin_lock(&swap_slk);
	*total = swap_vp ? (int)swap_nslots : 0;
	*used = swap_vp ? (int)swap_used : 0;
	spin_unlock(&swap_slk);
}
