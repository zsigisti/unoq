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
 * their address-space lock only.  The pagedaemon takes each address-space
 * lock with vm_trylock (a busy one is skipped: its holder may be waiting
 * for this very memory); the writes to the swap vnode take the mount
 * lock through the VOP wrappers.  The read side
 * (uvm_swap_in) runs from a fault that holds both locks.
 */
#include <sys/systm.h>
#include <sys/buf.h>
#include <machine/bootinfo.h>
#include <sys/proc.h>
#include <sys/pledge.h>
#include <sys/malloc.h>
#include <sys/vnode.h>
#include <sys/uio.h>
#include <sys/fcntl.h>
#include <sys/stat.h>
#include <sys/rwlock.h>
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
static uint8_t		*swap_bad;	/* write failed: reads give EIO */
static uint32_t		 swap_hint;
static struct spinlock	 swap_slk;
static int		 swap_draining;	/* swapoff: no new evictions */
/*
 * swapctl ON/OFF/STATS one at a time.  The area comes and goes under
 * swap_slk too: swap_vp is set last when it is complete, and cleared
 * (with swap_used checked 0) before anything is freed, and slot_alloc
 * gives out slots only while swap_vp is set.
 */
static struct rwlock	 swapctl_lock = RWLOCK_INITIALIZER("swapctl");

/*
 * Direct swap I/O.  For a swap file whose fs can map offsets to disk
 * blocks (vop_bmap), the block of every slot is looked up once at swapon
 * and pages go to the disk with a private buffer.  Through vn_rdwr each
 * pageout read the whole fs block into the buffer cache, copied the page
 * in and left a dirty buffer behind: four times the page in cache memory
 * at the moment memory was short.  swap_blk is two-level (pages of
 * SWB_PER entries) so it needs no large contiguous allocation.
 */
#define SWB_PER		(PAGE_SIZE / sizeof(uint32_t))
static uint32_t		**swap_blk;	/* slot -> DEV_BSIZE block, or NULL */
static size_t		 swap_nblkpg;
static dev_t		 swap_dev;

/*
 * Clustered pageout (direct I/O only): the pagedaemon queues up to SWCL
 * victims, copies them into one bounce buffer and writes every run of
 * slots that is contiguous on the disk as a single request.  One page per
 * synchronous write ran at the eMMC's small-write latency (~1 ms a page),
 * far slower than the processes filling memory.
 */
#define SWCL_ORDER	5
#define SWCL		(1 << SWCL_ORDER)	/* pages per batch */
#define SWRUN_MAX	((64 * 1024) / PAGE_SIZE)	/* pages per write */
static char		*swap_bounce;		/* SWCL pages, contiguous */
static struct victim {
	struct vmspace	*vm;
	vaddr_t		 va;
	paddr_t		 pa;
	uint64_t	 marker;
	uint32_t	 slot;
} swq[SWCL];
static int		 nswq;

static void
swap_blk_free(void)
{
	if (swap_bounce != NULL) {
		uvm_pages_free(DMAP_TO_PHYS(swap_bounce), SWCL_ORDER);
		swap_bounce = NULL;
	}
	if (swap_blk == NULL)
		return;
	for (size_t i = 0; i < swap_nblkpg; i++)
		if (swap_blk[i] != NULL)
			uvm_page_free_pa(DMAP_TO_PHYS(swap_blk[i]));
	free(swap_blk, M_DEVBUF, swap_nblkpg * sizeof(*swap_blk));
	swap_blk = NULL;
	swap_nblkpg = 0;
}

/*
 * Map every slot of a swap file to its disk block.  A device swaps
 * through vn_rdwr (swap_blk NULL), which takes no file system lock.  A
 * regular file must map: through the file it would take its file
 * system's lock under an address-space lock, the reverse of a read's
 * copyout, and swapping into a RAM file system (no block map) is
 * pointless anyway.  ENODEV if it can't.
 */
static int
swap_blk_build(struct vnode *vp)
{
	size_t npg = howmany(swap_nslots, SWB_PER);
	uint32_t n = 0;

	if (vp->v_type != VREG)
		return 0;
	if (VOP(vp, bmap) == NULL)
		return ENODEV;
	/* dirty cached blocks of the file must not land on swapped pages later */
	if (VOP(vp, fsync) != NULL)
		VOP(vp, fsync)(vp);
	swap_blk = malloc(npg * sizeof(*swap_blk), M_DEVBUF, M_WAITOK | M_ZERO);
	swap_nblkpg = npg;
	for (size_t i = 0; i < npg; i++) {
		paddr_t pa = uvm_page_alloc_wait(0);
		if (pa == 0)
			goto fail;
		swap_blk[i] = (uint32_t *)PHYS_TO_DMAP(pa);
	}
	for (; n < swap_nslots; n++) {
		dev_t dev;
		daddr_t blk;
		size_t contig;
		if (VOP(vp, bmap)(vp, (off_t)n * PAGE_SIZE, &dev, &blk,
		    &contig) != 0 || contig < PAGE_SIZE ||
		    (n > 0 && dev != swap_dev) || blk < 0 || blk > UINT32_MAX)
			break;
		swap_dev = dev;
		swap_blk[n / SWB_PER][n % SWB_PER] = (uint32_t)blk;
	}
	if (n < swap_nslots && n >= 16)
		swap_nslots = n;	/* a hole or tail fragment: swap only up to it */
	if (n == swap_nslots) {
		paddr_t bpa = uvm_pages_alloc(SWCL_ORDER, 0);
		if (bpa != 0)		/* without it: one page per write */
			swap_bounce = (char *)PHYS_TO_DMAP(bpa);
		return 0;
	}
fail:
	printf("swap: %s: can't map its blocks\n", swap_path);
	swap_blk_free();
	return ENODEV;
}

static int
slot_io_direct(int rw, uint32_t slot, paddr_t pa)
{
	struct buf b;

	memset(&b, 0, sizeof(b));
	b.b_flags = B_BUSY | B_RAW | (rw == UIO_READ ? B_READ : B_WRITE);
	b.b_dev = swap_dev;
	b.b_blkno = swap_blk[slot / SWB_PER][slot % SWB_PER];
	b.b_bcount = b.b_bufsize = PAGE_SIZE;
	b.b_data = (void *)PHYS_TO_DMAP(pa);
	bstrategy(&b);
	int err = biowait(&b);
	if (err == 0 && b.b_resid != 0)
		err = EIO;
	return err;
}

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
	for (uint32_t n = 0; swap_vp != NULL && n < swap_nslots; n++) {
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
		CLR(swap_bad, slot);
		swap_used--;
	}
	spin_unlock(&swap_slk);
}

/*
 * The write of a slot ended: free it if it died meanwhile.  A failed one
 * whose evicter put the page back has dropped that reference already
 * (uvm_swap_free); if fork copied the marker during the write, the copies
 * keep the slot, marked bad, until they are gone.
 */
static void
slot_written(uint32_t slot, int failed)
{
	spin_lock(&swap_slk);
	CLR(swap_busy, slot);
	if (BIT(swap_dead, slot)) {
		CLR(swap_dead, slot);
		CLR(swap_map, slot);
		CLR(swap_bad, slot);
		swap_refs[slot] = 0;
		swap_used--;
	} else if (failed)
		SET(swap_bad, slot);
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
	if (swap_blk != NULL)
		return slot_io_direct(rw, slot, pa);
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

	VM_ASSERT_LOCKED(vm);	/* shared: see the pm_lock check below */
	if (slot_busy(slot)) {
		/*
		 * Still being written.  Wait without the address-space lock:
		 * swq_flush takes it back before it marks the slot written,
		 * so holding it here would wait forever.  The caller retries.
		 */
		int depth = vm_lock_release_all(vm);
		while (slot_busy(slot))
			tsleep(&swap_busy[slot >> 3], 0, "swapbusy", hz / 10);
		vm_lock_reacquire(vm, depth);
		return 0;
	}
	pmap_unshare(vm->vm_pmap, va, 1);	/* swapoff comes here directly */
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
	spin_lock(&swap_slk);
	err = BIT(swap_bad, slot) ? EIO : 0;
	spin_unlock(&swap_slk);
	if (err == 0)
		err = slot_io(UIO_READ, slot, npa);
	if (err != 0) {
		uvm_page_free_pa(npa);
		printf("swap: read of slot %u failed (%d)\n", slot, err);
		return EIO;
	}
	/* other threads may have read it back too: the first one maps */
	spin_lock(&vm->vm_pmap->pm_lock);
	pte = pmap_pte_raw(vm->vm_pmap, va);
	if (vm->vm_gen != gen || pte == NULL || *pte != marker) {
		spin_unlock(&vm->vm_pmap->pm_lock);
		uvm_page_free_pa(npa);
		return 0;
	}
	*pte = 0;		/* pmap_enter counts it resident again */
	pmap_enter(vm->vm_pmap, va, npa, e->e_prot, 0);
	vm->vm_rss++;
	spin_unlock(&vm->vm_pmap->pm_lock);
	uvm_swap_free(slot);
	swap_pageins++;
	return 0;
}

/*
 * One page out: returns 1 if it went to swap.  Called with the address-
 * space lock held; it is dropped around the write:
 * the PTE is a swap marker before the lock is dropped, so nothing can
 * write the page meanwhile, and a fault on it waits for the busy slot.
 */
/* write npg pages from the bounce buffer at slots[0..] (contiguous on disk) */
static int
swap_write_run(uint32_t slot0, char *data, int npg)
{
	struct buf b;

	memset(&b, 0, sizeof(b));
	b.b_flags = B_BUSY | B_RAW | B_WRITE;
	b.b_dev = swap_dev;
	b.b_blkno = swap_blk[slot0 / SWB_PER][slot0 % SWB_PER];
	b.b_bcount = b.b_bufsize = (size_t)npg * PAGE_SIZE;
	b.b_data = data;
	bstrategy(&b);
	int err = biowait(&b);
	if (err == 0 && b.b_resid != 0)
		err = EIO;
	return err;
}

static int
slots_adjacent(uint32_t a, uint32_t b)
{
	return b == a + 1 && swap_blk[b / SWB_PER][b % SWB_PER] ==
	    swap_blk[a / SWB_PER][a % SWB_PER] + PAGE_SIZE / DEV_BSIZE;
}

/*
 * Write the queued victims (all of address space vm, whose lock we hold)
 * and finish them as evict() does one.  Returns the pages freed.
 */
static size_t
swq_flush(struct vmspace *vm)
{
	int n = nswq, err[SWCL];
	size_t freed = 0;

	if (n == 0)
		return 0;
	nswq = 0;
	for (int i = 0; i < n; i++)
		memcpy(swap_bounce + (size_t)i * PAGE_SIZE,
		    (void *)PHYS_TO_DMAP(swq[i].pa), PAGE_SIZE);
	int depth = vm_lock_release_all(vm);
	for (int i = 0; i < n;) {
		int j = i + 1;
		/* 64 KiB a request: vioblk's bounce buffer, and sdhc's chunk */
		while (j < n && j - i < SWRUN_MAX &&
		    slots_adjacent(swq[j - 1].slot, swq[j].slot))
			j++;
		int e = swap_write_run(swq[i].slot,
		    swap_bounce + (size_t)i * PAGE_SIZE, j - i);
		for (int k = i; k < j; k++)
			err[k] = e;
		i = j;
	}
	vm_lock_reacquire(vm, depth);
	for (int i = 0; i < n; i++) {
		struct victim *v = &swq[i];
		if (err[i]) {
			printf("swap: write of slot %u failed (%d)\n", v->slot,
			    err[i]);
			/* a fork meanwhile shares the table */
			pmap_unshare(vm->vm_pmap, v->va, 1);
			uint64_t *p = pmap_pte_raw(vm->vm_pmap, v->va);
			if (p && *p == v->marker) {
				*p = 0;
				pmap_enter(vm->vm_pmap, v->va, v->pa, PROT_READ, 0);
				vm->vm_rss++;
				uvm_swap_free(v->slot);	/* the marker's */
			} else
				uvm_page_unref(v->pa);
			slot_written(v->slot, 1);
			continue;
		}
		slot_written(v->slot, 0);
		uvm_page_unref(v->pa);
		__atomic_add_fetch(&swap_pageouts, 1, __ATOMIC_RELAXED);
		freed++;
	}
	return freed;
}

/* queue one page for swq_flush; 0 if no slot was free */
static int
swq_add(struct vmspace *vm, vaddr_t va, uint64_t *pte)
{
	struct victim *v = &swq[nswq];
	uint32_t slot;

	if (slot_alloc(&slot) != 0)
		return 0;
	v->vm = vm;
	v->va = va;
	v->pa = *pte & ATTR_ADDR_MASK;
	v->slot = slot;
	v->marker = SWP_MARK | ((uint64_t)slot << SWP_SHIFT);
	*pte = v->marker;
	dsb_ish();
	pmap_tlb_flush_va(vm->vm_pmap, va);
	vm->vm_pmap->pm_resident--;
	vm->vm_rss--;
	nswq++;
	return 1;
}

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
	err = slot_io(UIO_WRITE, slot, pa);	/* may sleep */
	if (err) {
		printf("swap: write of slot %u failed (%d)\n", slot, err);
		/* keep the data: put the page back if the PTE still waits */
		vm_lock_reacquire(vm, depth);
		pmap_unshare(vm->vm_pmap, va, 1);
		uint64_t *p = pmap_pte_raw(vm->vm_pmap, va);
		if (p && *p == marker) {
			*p = 0;
			pmap_enter(vm->vm_pmap, va, pa, PROT_READ, 0);
			vm->vm_rss++;
			uvm_swap_free(slot);	/* the marker's */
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
				freed += swq_flush(vm);
				if (vm->vm_gen != gen)
					goto out;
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
			if (pmap_is_shared(vm->vm_pmap, va)) {
				/* no memory for a table of its own: later */
				if (!pmap_unshare(vm->vm_pmap, va, 0)) {
					va = (va | L2_OFFSET);
					continue;
				}
				pte = pmap_pte_raw(vm->vm_pmap, va);
			}
			if (!(*pte & 1))
				continue;
			/* uvn_reclaim() frees it once nobody maps it */
			if (e->e_flags & ME_SHFILE) {
				if (*pte & ATTR_AF) {
					*pte &= ~ATTR_AF;
					cleared = 1;
				} else
					drop_clean(vm, va, pte, PHYS_TO_VM_PAGE(
					    *pte & ATTR_ADDR_MASK));
				continue;
			}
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
			/* with one reference left, a COW mark means nothing */
			if (pg == NULL || pg->refs != 1)
				continue;
			if (!uvm_swap_enabled() || swap_used >= swap_nslots)
				continue;	/* anon pages need swap space */
			if (*pte & ATTR_AF) {
				*pte &= ~ATTR_AF;	/* second chance */
				cleared = 1;
				continue;
			}
			if (swap_bounce != NULL) {
				if (!swq_add(vm, va, pte))
					goto out;
				if (nswq < SWCL)
					continue;
				freed += swq_flush(vm);
			} else
				freed += evict(vm, va, pte);
			if (uvm_page_nfree() >= swap_hiwat)
				goto out;
			if (vm->vm_gen != gen)	/* map changed while we slept */
				goto out;
		}
	}
	goto out;
out:
	freed += swq_flush(vm);
	if (cleared) {
		dsb_ish();
		pmap_tlb_flush_asid(vm->vm_pmap);
	}
	return freed;
}

/*
 * A reference on (at most max) user address spaces, for walks that
 * sleep.  ps_vmspace is set and cleared under ps_mtx (exec, exit).
 */
static int
swap_collect_vms(struct vmspace **vms, int max)
{
	struct process *pr;
	int n = 0;

	PROCTREE_LOCK();
	LIST_FOREACH(pr, &allprocess, ps_list) {
		if (n == max)
			break;
		if (pr->ps_flags & (PS_SYSTEM | PS_EXITING | PS_ZOMBIE))
			continue;
		mtx_enter(&pr->ps_mtx);
		if (pr->ps_vmspace != NULL) {
			__atomic_add_fetch(&pr->ps_vmspace->vm_refs, 1,
			    __ATOMIC_RELAXED);
			vms[n++] = pr->ps_vmspace;
		}
		mtx_leave(&pr->ps_mtx);
	}
	PROCTREE_UNLOCK();
	return n;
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
		/*
		 * Idle clean buffers first: dropping one costs at most a
		 * re-read, and the cache only grows while memory is
		 * plentiful, so nothing else gives its pages back.
		 */
		size_t nf = uvm_page_nfree();
		size_t freed = nf < swap_hiwat ? buf_shrink(swap_hiwat - nf) : 0;
		nf = uvm_page_nfree();
		if (nf < swap_hiwat)
			freed += uvn_reclaim(swap_hiwat - nf);
		if (uvm_page_nfree() >= swap_hiwat) {
			wakeup(&uvm_freewait);
			continue;
		}
		/*
		 * Take a reference on every address space first: scanning
		 * sleeps on swap I/O, and processes come and go meanwhile.
		 * The references keep the vmspaces (not the processes) alive.
		 */
		struct vmspace *vms[128];
		int nvm = swap_collect_vms(vms, nitems(vms));
		/* two passes: the first one may only clear Access Flags */
		for (int pass = 0; pass < 2; pass++) {
			for (int i = 0; i < nvm; i++) {
				if (vms[i] == NULL)
					continue;
				/*
				 * Only our reference left: the process is gone.
				 * Writing its pages out would be wasted, and
				 * its memory and swap slots are freed when we
				 * let go: do that now, not after the pass.
				 */
				if (__atomic_load_n(&vms[i]->vm_refs,
				    __ATOMIC_ACQUIRE) == 1) {
					uvmspace_free(vms[i]);
					vms[i] = NULL;
					continue;
				}
				if (uvm_page_nfree() >= swap_hiwat)
					break;
				if (!vm_trylock(vms[i]))
					continue;
				freed += scan_vmspace(vms[i]);
				vm_unlock(vms[i]);
			}
			nf = uvm_page_nfree();
			if (nf < swap_hiwat)
				freed += uvn_reclaim(swap_hiwat - nf);
		}
		for (int i = 0; i < nvm; i++)
			if (vms[i] != NULL)
				uvmspace_free(vms[i]);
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
	uint32_t ns = size / PAGE_SIZE;
	swap_map = malloc(howmany(ns, 8), M_DEVBUF, M_WAITOK | M_ZERO);
	swap_busy = malloc(howmany(ns, 8), M_DEVBUF, M_WAITOK | M_ZERO);
	swap_dead = malloc(howmany(ns, 8), M_DEVBUF, M_WAITOK | M_ZERO);
	swap_bad = malloc(howmany(ns, 8), M_DEVBUF, M_WAITOK | M_ZERO);
	swap_refs = malloc(ns * sizeof(uint16_t), M_DEVBUF,
	    M_WAITOK | M_ZERO);
	swap_used = 0;
	swap_nslots = ns;	/* no slot is used before swap_vp is set */
	strlcpy(swap_path, path, sizeof(swap_path));
	if ((err = swap_blk_build(vp)) != 0) {
		free(swap_map, M_DEVBUF, 0);
		free(swap_busy, M_DEVBUF, 0);
		free(swap_dead, M_DEVBUF, 0);
		free(swap_bad, M_DEVBUF, 0);
		free(swap_refs, M_DEVBUF, 0);
		swap_map = swap_busy = swap_dead = swap_bad = NULL;
		swap_refs = NULL;
		swap_nslots = 0;
		vrele(vp);
		free(path, M_TEMP, MAXPATHLEN);
		return err;
	}
	free(path, M_TEMP, MAXPATHLEN);
	spin_lock(&swap_slk);
	swap_vp = vp;		/* keeps our reference; now complete */
	spin_unlock(&swap_slk);
	printf("swap: %s, %u MiB%s\n", swap_path,
	    (unsigned)(swap_nslots / (1048576 / PAGE_SIZE)),
	    swap_blk != NULL ? ", direct I/O" : "");
	wakeup(&pagedaemon_chan);
	return 0;
}

/* swapoff: read every swapped page of every address space back in */
static int
swap_drain(void)
{
	struct vmspace *vms[128];
	int nvm = swap_collect_vms(vms, nitems(vms)), err = 0;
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
				/* a busy slot returns at once: try it again */
				pte = pmap_pte_raw(vm->vm_pmap, va);
				if (pte && IS_SWP(*pte))
					va -= PAGE_SIZE;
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

/* swapctl_lock held */
static int
swap_off(void)
{
	struct vnode *vp;
	uint8_t *map, *busy, *dead, *bad;
	uint16_t *refs;
	int err = 0;

	rw_assert_wrlock(&swapctl_lock);
	if (swap_vp == NULL)
		return ENXIO;
	swap_draining = 1;
	for (int t = 0; t < 50 && swap_used; t++) {
		if ((err = swap_drain()) != 0)
			break;
		if (swap_used)
			tsleep(&swap_busy, 0, "swapoff", hz / 10);
	}
	/* the last check and the detach together: no slot in between */
	spin_lock(&swap_slk);
	if (err || swap_used) {
		spin_unlock(&swap_slk);
		swap_draining = 0;
		return err ? err : EBUSY;
	}
	vp = swap_vp;
	swap_vp = NULL;
	map = swap_map;
	busy = swap_busy;
	dead = swap_dead;
	bad = swap_bad;
	refs = swap_refs;
	swap_map = swap_busy = swap_dead = swap_bad = NULL;
	swap_refs = NULL;
	swap_nslots = 0;
	spin_unlock(&swap_slk);
	swap_draining = 0;
	vrele(vp);
	swap_blk_free();	/* only used for slots in use: there are none */
	free(map, M_DEVBUF, 0);
	free(busy, M_DEVBUF, 0);
	free(dead, M_DEVBUF, 0);
	free(bad, M_DEVBUF, 0);
	free(refs, M_DEVBUF, 0);
	return 0;
}

int
sys_swapctl(struct proc *p, uint64_t *args, register_t *retval)
{
	int cmd = (int)args[0], misc = (int)args[2];
	void *arg = (void *)args[1];
	int err;

	if ((err = pledge_swapctl(p, cmd)) != 0)
		return err;
	switch (cmd) {
	case SWAP_NSWAP:
		retval[0] = swap_vp != NULL;
		return 0;
	case SWAP_STATS: {
		struct swapent se;

		rw_enter_read(&swapctl_lock);
		if (misc < 1 || swap_vp == NULL) {
			rw_exit_read(&swapctl_lock);
			retval[0] = 0;
			return 0;
		}
		memset(&se, 0, sizeof(se));
		se.se_dev = swap_vp->v_rdev;
		se.se_flags = SWF_INUSE | SWF_ENABLE;
		se.se_nblks = swap_nslots * (PAGE_SIZE / 512);
		se.se_inuse = swap_used * (PAGE_SIZE / 512);
		strlcpy(se.se_path, swap_path, sizeof(se.se_path));
		rw_exit_read(&swapctl_lock);
		if ((err = copyout(&se, arg, sizeof(se))) != 0)
			return err;
		retval[0] = 1;
		return 0;
	}
	case SWAP_ON:
		if ((err = suser(p)) != 0)
			return err;
		rw_enter_write(&swapctl_lock);
		err = swap_on(p, arg);
		rw_exit_write(&swapctl_lock);
		return err;
	case SWAP_OFF:
		if ((err = suser(p)) != 0)
			return err;
		rw_enter_write(&swapctl_lock);
		err = swap_off();
		rw_exit_write(&swapctl_lock);
		return err;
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
