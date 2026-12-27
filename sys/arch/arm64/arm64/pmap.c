/*
 * Physical map: AArch64 4K-granule, 39-bit VA, three levels.
 *
 * Kernel half (TTBR1) inherits the loader's tables: DMAP of all RAM plus
 * the kernel image.  User halves (TTBR0) are per-process roots tagged
 * with an 8-bit ASID.  Table pages are always reached through the DMAP.
 */
#include <sys/systm.h>
#include <sys/malloc.h>
#include <machine/pmap.h>
#include <machine/cpufunc.h>
#include <machine/cpu.h>
#include <sys/lock.h>
#include <uvm/uvm_page.h>
#include <uvm/uvm_swap.h>

struct pmap	kernel_pmap;
static paddr_t	ptpool_next, ptpool_end;
static vaddr_t	devmap_next = DEVMAP_BASE;
static uint64_t	*kl1;

extern char	_text[], _etext[], _rodata[], _erodata[], _end[];

static inline uint64_t *
pa2va(paddr_t pa)
{
	return (uint64_t *)PHYS_TO_DMAP(pa);
}

paddr_t
pmap_steal_page(void)
{
	paddr_t pa;

	if (uvm_page_ready())
		return uvm_page_alloc_pa(UVM_ZERO);
	if (ptpool_next >= ptpool_end)
		panic("pmap: boot table pool exhausted");
	pa = ptpool_next;
	ptpool_next += PAGE_SIZE;
	memset(pa2va(pa), 0, PAGE_SIZE);
	return pa;
}

void
pmap_bootstrap(struct bootinfo *bi)
{
	ptpool_next = bi->bi_ptpool_pa;
	ptpool_end = bi->bi_ptpool_pa + bi->bi_ptpool_npages * PAGE_SIZE;
	kl1 = pa2va(bi->bi_ttbr1);
	kernel_pmap.pm_l1pa = bi->bi_ttbr1;
	kernel_pmap.pm_l1 = kl1;
	kernel_pmap.pm_asid = 0;
	/* no user mappings until the first process: drop the identity map */
	WRITE_SPECIALREG(ttbr0_el1, 0);
	/* EPD0: no TTBR0 walks while there is no user pmap */
	WRITE_SPECIALREG(tcr_el1, READ_SPECIALREG(tcr_el1) | (1ULL << 7));
	isb();
	__asm volatile("tlbi vmalle1is; dsb ish; isb" ::: "memory");
}

/*
 * Large mappings: 2 MiB of private anonymous memory in one L2 block entry,
 * which is one TLB entry where pages take 512.
 *
 * Every block has an L3 table in reserve, filled in with the same frames as
 * pages (the first frame's vm_page remembers it).  Whoever only looks a PTE
 * up is shown that table; whoever wants to change one calls pmap_unshare()
 * first, as for a table shared since fork, and that puts the table in the
 * block's place.  So going back to pages needs no memory and cannot fail,
 * and nothing outside this file has to know about blocks.
 */
static inline int
is_huge(uint64_t e)
{
	return (e & (ATTR_DESCR_MASK | ATTR_nG)) == (L2_BLOCK | ATTR_nG);
}

static inline paddr_t
huge_table(uint64_t e)
{
	return (paddr_t)PHYS_TO_VM_PAGE(e & ATTR_ADDR_MASK)->next << PAGE_SHIFT;
}

/* Walk (and optionally build) to the L3 entry for va. */
static uint64_t *
pte_walk(uint64_t *l1, vaddr_t va, int create)
{
	uint64_t *l2, *l3, e2;
	unsigned i1 = (va >> L1_SHIFT) & Ln_ADDR_MASK;
	unsigned i2 = (va >> L2_SHIFT) & Ln_ADDR_MASK;
	unsigned i3 = (va >> L3_SHIFT) & Ln_ADDR_MASK;

	if ((l1[i1] & ATTR_DESCR_MASK) != L1_TABLE) {
		if (!create || l1[i1] != 0)
			return NULL;
		l1[i1] = pmap_steal_page() | L1_TABLE;
		dsb_ish();
	}
	l2 = pa2va(l1[i1] & ATTR_ADDR_MASK);
	e2 = __atomic_load_n(&l2[i2], __ATOMIC_ACQUIRE);
	if (is_huge(e2))
		return (uint64_t *)pa2va(huge_table(e2)) + i3;
	if ((l2[i2] & ATTR_DESCR_MASK) != L2_TABLE) {
		if ((l2[i2] & ATTR_DESCR_MASK) == L2_BLOCK) {
			/* split a 2M block into pages (kernel image) */
			if (!create)
				return &l2[i2];
			paddr_t npa = pmap_steal_page();
			uint64_t *n = pa2va(npa), blk = l2[i2];
			for (int i = 0; i < Ln_ENTRIES; i++)
				n[i] = (blk & ~ATTR_DESCR_MASK) +
				    ((uint64_t)i << L3_SHIFT) + L3_PAGE;
			dsb_ish();
			l2[i2] = npa | L2_TABLE;
			dsb_ish();
			__asm volatile("tlbi vmalle1is; dsb ish; isb");
		} else {
			if (!create)
				return NULL;
			l2[i2] = pmap_steal_page() | L2_TABLE;
			dsb_ish();
		}
	}
	l3 = pa2va(l2[i2] & ATTR_ADDR_MASK);
	return &l3[i3];
}

static uint64_t
pte_attr(int prot, int cache, int user)
{
	uint64_t a = ATTR_AF | L3_PAGE;

	switch (cache) {
	case PMAP_CACHE_DEV:
		a |= ATTR_IDX(MAIR_IDX_DEVICE) | ATTR_UXN | ATTR_PXN;
		break;
	case PMAP_CACHE_NC:
		a |= ATTR_IDX(MAIR_IDX_NC) | ATTR_SH_IS;
		break;
	default:
		a |= ATTR_IDX(MAIR_IDX_WB) | ATTR_SH_IS;
	}
	if (user) {
		a |= ATTR_nG | ATTR_PXN;
		/* PROT_NONE: the page stays, the program can't get at it */
		a |= (prot & PROT_WRITE) ? ATTR_AP_URW :
		    (prot & (PROT_READ | PROT_EXEC)) ? ATTR_AP_URO : ATTR_AP_KRO;
		if (!(prot & PROT_EXEC))
			a |= ATTR_UXN;
	} else {
		a |= ATTR_UXN;
		a |= (prot & PROT_WRITE) ? ATTR_AP_KRW : ATTR_AP_KRO;
		if (!(prot & PROT_EXEC))
			a |= ATTR_PXN;
	}
	return a;
}

void
pmap_kenter(vaddr_t va, paddr_t pa, int prot, int cache)
{
	uint64_t *pte = pte_walk(kl1, va, 1);

	*pte = pa | pte_attr(prot, cache, 0);
	dsb_ish();
	__asm volatile("tlbi vaale1is, %0; dsb ish; isb" :: "r"(va >> 12));
}

void
pmap_kremove(vaddr_t va, size_t len)
{
	for (vaddr_t end = va + len; va < end; va += PAGE_SIZE) {
		uint64_t *pte = pte_walk(kl1, va, 0);
		if (pte) {
			*pte = 0;
			dsb_ish();
			__asm volatile("tlbi vaale1is, %0" :: "r"(va >> 12));
		}
	}
	__asm volatile("dsb ish; isb");
}

int
pmap_kextract(vaddr_t va, paddr_t *pa)
{
	if (va >= DMAP_BASE && va < DMAP_BASE + DMAP_SIZE) {
		*pa = DMAP_TO_PHYS(va);
		return 1;
	}
	uint64_t *pte = pte_walk(kl1, va, 0);
	if (pte == NULL || (*pte & 1) == 0)
		return 0;
	if ((*pte & ATTR_DESCR_MASK) == L2_BLOCK)
		*pa = (*pte & ATTR_ADDR_MASK & ~L2_OFFSET) | (va & L2_OFFSET);
	else
		*pa = (*pte & ATTR_ADDR_MASK) | (va & PAGE_MASK);
	return 1;
}

vaddr_t
pmap_mapdev_attr(paddr_t pa, size_t len, int cache)
{
	paddr_t base = trunc_page(pa);
	size_t sz = round_page(pa + len) - base;
	vaddr_t va = devmap_next;

	if (va + sz > DEVMAP_BASE + DEVMAP_SIZE)
		panic("pmap_mapdev: devmap full");
	devmap_next += sz + PAGE_SIZE;	/* guard page */
	for (size_t o = 0; o < sz; o += PAGE_SIZE)
		pmap_kenter(va + o, base + o, PROT_READ | PROT_WRITE, cache);
	return va + (pa - base);
}

vaddr_t
pmap_mapdev(paddr_t pa, size_t len)
{
	return pmap_mapdev_attr(pa, len, PMAP_CACHE_DEV);
}

/* W^X for the kernel image: text RX, rodata R, everything else RW NX. */
void
pmap_protect_kernel(void)
{
	for (vaddr_t va = KERNBASE; va < round_page((vaddr_t)_end);
	    va += PAGE_SIZE) {
		uint64_t *pte = pte_walk(kl1, va, 1);
		uint64_t pa = *pte & ATTR_ADDR_MASK;
		int prot = PROT_READ | PROT_WRITE;
		if (va >= (vaddr_t)_text && va < (vaddr_t)_etext)
			prot = PROT_READ | PROT_EXEC;
		else if (va >= (vaddr_t)_rodata && va < (vaddr_t)_erodata)
			prot = PROT_READ;
		*pte = pa | pte_attr(prot, PMAP_CACHE_WB, 0);
	}
	__asm volatile("dsb ish; tlbi vmalle1is; dsb ish; isb" ::: "memory");
}

/* ---------------- user pmaps ---------------- */

static uint32_t	asid_gen = 1;
static uint16_t	asid_next = 1;
#define MAXASID	256

pmap_t
pmap_create(void)
{
	pmap_t pm = malloc(sizeof(*pm), M_DEVBUF, M_WAITOK | M_ZERO);

	pm->pm_l1pa = uvm_page_alloc_pa(UVM_ZERO);
	pm->pm_l1 = pa2va(pm->pm_l1pa);
	pm->pm_refs = 1;
	return pm;
}

/* Free table pages (not the mapped frames: uvm owns those). */
void
pmap_destroy(pmap_t pm)
{
	if (--pm->pm_refs > 0)
		return;
	for (int i1 = 0; i1 < Ln_ENTRIES; i1++) {
		uint64_t e1 = pm->pm_l1[i1];
		if ((e1 & ATTR_DESCR_MASK) != L1_TABLE)
			continue;
		uint64_t *l2 = pa2va(e1 & ATTR_ADDR_MASK);
		for (int i2 = 0; i2 < Ln_ENTRIES; i2++)
			if ((l2[i2] & ATTR_DESCR_MASK) == L2_TABLE)
				uvm_page_free_pa(l2[i2] & ATTR_ADDR_MASK);
		uvm_page_free_pa(e1 & ATTR_ADDR_MASK);
	}
	uvm_page_free_pa(pm->pm_l1pa);
	if (pm->pm_asid_gen == asid_gen)
		pmap_tlb_flush_asid(pm);
	free(pm, M_DEVBUF, sizeof(*pm));
}

uint64_t *
pmap_pte(pmap_t pm, vaddr_t va)
{
	uint64_t *pte = pte_walk(pm->pm_l1, va, 0);
	if (pte && (*pte & ATTR_DESCR_MASK) != L3_PAGE)
		return NULL;
	return pte;
}

/* The L3 slot for va whatever it holds (swap markers included), or NULL
 * when no page table covers it. */
uint64_t *
pmap_pte_raw(pmap_t pm, vaddr_t va)
{
	return pte_walk(pm->pm_l1, va, 0);
}

/*
 * The L3 table covering va: its 512 entries map the 2 MiB aligned block
 * around va.  NULL when there is none and !create.  User pmaps only (no
 * block mappings).  Lets fork and unmap walk a table at a time instead
 * of three levels per page.
 */
uint64_t *
pmap_l3_table(pmap_t pm, vaddr_t va, int create)
{
	return pte_walk(pm->pm_l1, va & ~(vaddr_t)L2_OFFSET, create);
}

/*
 * Make sure the tables down to va's L3 table exist, for a caller that
 * holds the address-space lock shared and will change the PTE under
 * pm_lock (where pte_walk must not allocate: that may sleep).  The page
 * for a missing level is allocated with no lock held and installed
 * under pm_lock unless another fault installed one first.  Tables are
 * only freed by pmap_destroy, so they stay once present.  A table shared
 * with another process since fork becomes our own.
 */
void
pmap_prepare(pmap_t pm, vaddr_t va)
{
	for (;;) {
		uint64_t *l1 = pm->pm_l1, *slot;
		unsigned i1 = (va >> L1_SHIFT) & Ln_ADDR_MASK;
		unsigned i2 = (va >> L2_SHIFT) & Ln_ADDR_MASK;

		if ((__atomic_load_n(&l1[i1], __ATOMIC_ACQUIRE) &
		    ATTR_DESCR_MASK) != L1_TABLE)
			slot = &l1[i1];
		else {
			uint64_t *l2 = pa2va(l1[i1] & ATTR_ADDR_MASK);
			if ((__atomic_load_n(&l2[i2], __ATOMIC_ACQUIRE) &
			    ATTR_DESCR_MASK) == L2_TABLE) {
				pmap_unshare(pm, va, 1);
				return;
			}
			slot = &l2[i2];
			/* another fault got there first: nothing is empty */
			if (is_huge(__atomic_load_n(slot, __ATOMIC_ACQUIRE)))
				return;
		}
		paddr_t npa = pmap_steal_page();	/* may sleep */
		int used = 0;

		spin_lock(&pm->pm_lock);
		if (*slot == 0) {
			dsb_ish();	/* the zeroed table before the link */
			__atomic_store_n(slot, npa | L1_TABLE, __ATOMIC_RELEASE);
			used = 1;
		}
		spin_unlock(&pm->pm_lock);
		if (!used)
			uvm_page_free_pa(npa);
	}
}

/*
 * Page tables shared by fork.
 *
 * fork gives the child the parent's L3 tables (2 MiB of address space
 * each) instead of copying their entries: both L2 entries point to the
 * same table and carry L2_TBL_SHARED, which makes everything below it
 * read-only.  The table's vm_page counts its users.  Its pages and swap
 * slots are referenced once, by the table.
 *
 * While its L2 entry has the mark, nobody may change the table through
 * that pmap.  The first fault that has to (any write, a page not there
 * yet) calls pmap_unshare(): with other users left the pmap gets a copy,
 * every page then belongs to both tables and is marked copy-on-write in
 * both; the last user simply takes the table over.  So fork + exec and
 * fork + exit copy only the tables that are written meanwhile, and a
 * parent whose child is gone copies nothing.
 *
 * pt_lock covers a table's user count and its entries while shared.
 * Order: pm_lock -> pt_lock -> swap_slk.
 */
#define NPTLOCK	64
static struct spinlock	pt_locks[NPTLOCK];

static inline struct spinlock *
pt_lock(paddr_t table)
{
	return &pt_locks[(table >> PAGE_SHIFT) % NPTLOCK];
}

static uint64_t *
l2_slot(pmap_t pm, vaddr_t va)
{
	uint64_t e1 = __atomic_load_n(&pm->pm_l1[(va >> L1_SHIFT) &
	    Ln_ADDR_MASK], __ATOMIC_ACQUIRE);

	if ((e1 & ATTR_DESCR_MASK) != L1_TABLE)
		return NULL;
	return (uint64_t *)pa2va(e1 & ATTR_ADDR_MASK) +
	    ((va >> L2_SHIFT) & Ln_ADDR_MASK);
}

/* Does changing a PTE around va take a pmap_unshare() first? */
int
pmap_is_shared(pmap_t pm, vaddr_t va)
{
	uint64_t *slot = l2_slot(pm, va), e;

	if (slot == NULL)
		return 0;
	e = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
	return (e & L2_TBL_SHARED) != 0 || is_huge(e);
}

int
pmap_is_huge(pmap_t pm, vaddr_t va)
{
	uint64_t *slot = l2_slot(pm, va);

	return slot != NULL && is_huge(__atomic_load_n(slot, __ATOMIC_ACQUIRE));
}

/*
 * Map the 2 MiB at va (aligned) to the 512 frames at pa, if nothing is
 * mapped there.  The address space is locked shared; may sleep.
 * Returns 0 if something is there, or no memory for a table was left.
 */
int
pmap_enter_huge(pmap_t pm, vaddr_t va, paddr_t pa, int prot)
{
	uint64_t *slot, *l3, e, a = pte_attr(prot, PMAP_CACHE_WB, 1);
	paddr_t t = 0, npa;

	while ((slot = l2_slot(pm, va)) == NULL) {
		uint64_t *s1 = &pm->pm_l1[(va >> L1_SHIFT) & Ln_ADDR_MASK];

		npa = pmap_steal_page();
		spin_lock(&pm->pm_lock);
		if (*s1 == 0) {
			dsb_ish();
			__atomic_store_n(s1, npa | L1_TABLE, __ATOMIC_RELEASE);
			npa = 0;
		}
		spin_unlock(&pm->pm_lock);
		if (npa != 0)
			uvm_page_free_pa(npa);
	}
	if (__atomic_load_n(slot, __ATOMIC_ACQUIRE) == 0 &&
	    (t = uvm_pages_alloc(0, 0)) == 0)
		return 0;
	spin_lock(&pm->pm_lock);
	e = *slot;
	if (e != 0) {
		/* a table left from an earlier mapping will do, if empty */
		npa = e & ATTR_ADDR_MASK;
		l3 = pa2va(npa);
		if ((e & ATTR_DESCR_MASK) != L2_TABLE || (e & L2_TBL_SHARED))
			goto no;
		for (int i = 0; i < Ln_ENTRIES; i++)
			if (l3[i] != 0)
				goto no;
		__atomic_store_n(slot, 0, __ATOMIC_RELEASE);
		pmap_tlb_flush_asid(pm);
	} else {
		if ((npa = t) == 0)
			goto no;	/* it was there a moment ago */
		t = 0;
		l3 = pa2va(npa);
	}
	for (int i = 0; i < Ln_ENTRIES; i++)
		l3[i] = (pa + ((paddr_t)i << L3_SHIFT)) | a;
	PHYS_TO_VM_PAGE(pa)->next = npa >> PAGE_SHIFT;
	dsb_ish();
	__atomic_store_n(slot, pa | (a & ~ATTR_DESCR_MASK) | L2_BLOCK,
	    __ATOMIC_RELEASE);
	dsb_ish();
	__asm volatile("isb");
	pm->pm_resident += Ln_ENTRIES;
	spin_unlock(&pm->pm_lock);
	if (t != 0)
		uvm_page_free_pa(t);
	return 1;
no:
	spin_unlock(&pm->pm_lock);
	if (t != 0)
		uvm_page_free_pa(t);
	return 0;
}

/* A block back to pages.  pm_lock held, or the address space exclusively. */
static void
huge_split(pmap_t pm, uint64_t *slot, vaddr_t va)
{
	paddr_t t = huge_table(*slot);

	/* break before make: who faults meanwhile waits for pm_lock */
	__atomic_store_n(slot, 0, __ATOMIC_RELEASE);
	dsb_ish();
	pmap_tlb_flush_va(pm, va);
	__atomic_store_n(slot, t | L2_TABLE, __ATOMIC_RELEASE);
	dsb_ish();
}

/*
 * fork: npm uses opm's table for the 2 MiB around va too.  Both address
 * spaces are exclusively ours.  Returns 1 if opm lost write access: the
 * caller flushes its TLB before the child may run.
 */
int
pmap_share(pmap_t opm, pmap_t npm, vaddr_t va)
{
	uint64_t *os = l2_slot(opm, va), *l1 = npm->pm_l1, *ns;
	unsigned i1 = (va >> L1_SHIFT) & Ln_ADDR_MASK;
	int changed = 0;

	if (os != NULL && is_huge(*os))
		huge_split(opm, os, va);
	if (os == NULL || (*os & ATTR_DESCR_MASK) != L2_TABLE)
		return 0;
	if (l1[i1] == 0) {
		l1[i1] = pmap_steal_page() | L1_TABLE;
		dsb_ish();
	}
	ns = l2_slot(npm, va);
	if (*ns != 0)
		return 0;	/* another entry in the same 2 MiB did it */
	uvm_page_ref(*os & ATTR_ADDR_MASK);
	if (!(*os & L2_TBL_SHARED)) {
		__atomic_store_n(os, *os | L2_TBL_SHARED, __ATOMIC_RELEASE);
		changed = 1;
	}
	*ns = *os;
	dsb_ish();
	return changed;
}

/* Every page of table t gets a second user, table n (being filled). */
static void
table_copy(uint64_t *t, uint64_t *n)
{
	for (int i = 0; i < Ln_ENTRIES; i++) {
		uint64_t v = t[i];

		if (v == 0) {
			n[i] = 0;
			continue;
		}
		if (IS_SWP(v))
			uvm_swap_ref(SWP_SLOT(v));
		else {
			uvm_page_ref(v & ATTR_ADDR_MASK);
			/* read-only pages too: mprotect may come later */
			if (!(v & ATTR_SW_COW)) {
				v = pte_readonly(v) | ATTR_SW_COW;
				t[i] = v;
			}
		}
		n[i] = v;
	}
}

/*
 * Make the table around va pm's own, if it is shared, and make it a table,
 * if it is a large mapping.  The address space
 * is locked, shared or exclusive.  Without `wait' it does not sleep for
 * memory: returns 0 if there was none and the table is still shared.
 */
int
pmap_unshare(pmap_t pm, vaddr_t va, int wait)
{
	uint64_t *slot = l2_slot(pm, va), e;
	paddr_t npa = 0, t;
	struct spinlock *pl;

	if (slot != NULL && is_huge(__atomic_load_n(slot, __ATOMIC_ACQUIRE))) {
		spin_lock(&pm->pm_lock);
		if (is_huge(*slot))
			huge_split(pm, slot, va);
		spin_unlock(&pm->pm_lock);
		return 1;
	}
	while (slot != NULL && (__atomic_load_n(slot, __ATOMIC_ACQUIRE) &
	    L2_TBL_SHARED)) {
		spin_lock(&pm->pm_lock);
		e = *slot;
		if (!(e & L2_TBL_SHARED)) {
			spin_unlock(&pm->pm_lock);
			break;		/* another thread did it */
		}
		t = e & ATTR_ADDR_MASK;
		pl = pt_lock(t);
		spin_lock(pl);
		if (PHYS_TO_VM_PAGE(t)->refs > 1 && npa == 0) {
			spin_unlock(pl);
			spin_unlock(&pm->pm_lock);
			npa = wait ? uvm_page_alloc_pa(0) :
			    uvm_pages_alloc(0, 0);
			if (npa == 0)
				return 0;
			continue;
		}
		if (PHYS_TO_VM_PAGE(t)->refs > 1) {
			table_copy(pa2va(t), pa2va(npa));
			/* break before make; a thread that faults on the
			 * gap waits for pm_lock and tries again */
			__atomic_store_n(slot, 0, __ATOMIC_RELEASE);
			pmap_tlb_flush_asid(pm);
			__atomic_store_n(slot, npa | L2_TABLE,
			    __ATOMIC_RELEASE);
			dsb_ish();
			uvm_page_unref(t);
			npa = 0;
		} else {
			__atomic_store_n(slot, e & ~L2_TBL_SHARED,
			    __ATOMIC_RELEASE);
			pmap_tlb_flush_asid(pm);
		}
		spin_unlock(pl);
		spin_unlock(&pm->pm_lock);
	}
	if (npa != 0)
		uvm_page_free_pa(npa);
	return 1;
}

/* One user of a shared table less (no L2 entry or TLB leads there from
 * it any more); the last one frees the pages, the slots and the table. */
static void
table_drop(paddr_t t)
{
	struct spinlock *pl = pt_lock(t);
	uint64_t *l3 = pa2va(t);

	spin_lock(pl);
	if (PHYS_TO_VM_PAGE(t)->refs > 1) {
		uvm_page_unref(t);
		spin_unlock(pl);
		return;
	}
	spin_unlock(pl);
	for (int i = 0; i < Ln_ENTRIES; i++) {
		if (l3[i] == 0)
			continue;
		if (IS_SWP(l3[i]))
			uvm_swap_free(SWP_SLOT(l3[i]));
		else
			uvm_page_unref(l3[i] & ATTR_ADDR_MASK);
	}
	uvm_page_free_pa(t);
}

/* munmap of the whole 2 MiB around va, whose table is shared or which are
 * one large mapping. */
void
pmap_drop_shared(pmap_t pm, vaddr_t va)
{
	uint64_t *slot = l2_slot(pm, va), e = *slot;
	uint64_t *l3 = pa2va(e & ATTR_ADDR_MASK);

	if (is_huge(e)) {
		paddr_t t = huge_table(e);

		__atomic_store_n(slot, 0, __ATOMIC_RELEASE);
		dsb_ish();
		pmap_tlb_flush_va(pm, va);
		pm->pm_resident -= Ln_ENTRIES;
		uvm_pages_unref(e & ATTR_ADDR_MASK, L2_SHIFT - PAGE_SHIFT);
		uvm_page_free_pa(t);
		return;
	}
	for (int i = 0; i < Ln_ENTRIES; i++)
		if (l3[i] & 1)
			pm->pm_resident--;
	__atomic_store_n(slot, 0, __ATOMIC_RELEASE);
	pmap_tlb_flush_asid(pm);
	table_drop(e & ATTR_ADDR_MASK);
}

/* The address space goes away: all of them, with one TLB flush. */
void
pmap_drop_all_shared(pmap_t pm)
{
	int found = 0;

	for (int pass = 0; pass < 2; pass++) {
		for (int i1 = 0; i1 < Ln_ENTRIES; i1++) {
			uint64_t e1 = pm->pm_l1[i1];
			if ((e1 & ATTR_DESCR_MASK) != L1_TABLE)
				continue;
			uint64_t *l2 = pa2va(e1 & ATTR_ADDR_MASK);
			for (int i2 = 0; i2 < Ln_ENTRIES; i2++) {
				if (!(l2[i2] & L2_TBL_SHARED))
					continue;
				if (pass == 0) {
					/* invalid, but remembers the table */
					l2[i2] &= ~ATTR_DESCR_MASK;
					found = 1;
				} else {
					table_drop(l2[i2] & ATTR_ADDR_MASK);
					l2[i2] = 0;
				}
			}
		}
		if (!found)
			return;
		if (pass == 0)
			pmap_tlb_flush_asid(pm);
	}
}

/*
 * Map the n frames pa[] at va.. (inside one L3 table, prepared)
 * where nothing is mapped yet, for a fault that brings in several pages.
 * pm_lock is held.  An empty entry is never in the TLB, so this takes
 * one barrier instead of one per page.  Pages whose entry was in use are
 * left alone and reported in *skipped (bit i).  Returns the number mapped.
 */
int
pmap_enter_new(pmap_t pm, vaddr_t va, const paddr_t *pa, int n, int prot, int flags,
    uint64_t *skipped)
{
	uint64_t *pte = pte_walk(pm->pm_l1, va, 0);
	uint64_t a = pte_attr(prot, PMAP_CACHE_WB, 1);
	int done = 0;

	/* a large one is full, which the loop below finds */
	KASSERT(!pmap_is_shared(pm, va) || pmap_is_huge(pm, va));
	if (flags & (PMAP_COW | PMAP_FCLEAN))
		a = pte_readonly(a) |
		    (flags & PMAP_COW ? ATTR_SW_COW : 0) |
		    (flags & PMAP_FCLEAN ? ATTR_SW_FCLEAN : 0);
	if (prot & PROT_EXEC) {
		/* I/D coherence before anyone can run it */
		for (int i = 0; i < n; i++)
			dcache_wb_poc(PHYS_TO_DMAP(pa[i]), PAGE_SIZE);
		__asm volatile("ic ialluis; dsb ish; isb" ::: "memory");
	}
	dsb_ish();
	*skipped = 0;
	for (int i = 0; i < n; i++) {
		if (pte[i] != 0) {
			*skipped |= 1ULL << i;
			continue;
		}
		pte[i] = pa[i] | a;
		done++;
	}
	pm->pm_resident += done;
	dsb_ish();
	__asm volatile("isb");
	return done;
}

/* Store a swap marker for va (fork hands the child a share of a slot). */
void
pmap_set_swap(pmap_t pm, vaddr_t va, uint64_t marker)
{
	*pte_walk(pm->pm_l1, va, 1) = marker;
	dsb_ish();
}

int
pmap_enter(pmap_t pm, vaddr_t va, paddr_t pa, int prot, int flags)
{
	uint64_t *pte = pte_walk(pm->pm_l1, va, 1);
	uint64_t old = *pte, e = pa | pte_attr(prot, PMAP_CACHE_WB, 1);

	KASSERT(!pmap_is_shared(pm, va));	/* pmap_prepare/unshare first */
	if (flags & PMAP_COW)
		e = pte_readonly(e) | ATTR_SW_COW;
	if (flags & PMAP_FCLEAN)
		e = pte_readonly(e) | ATTR_SW_FCLEAN;
	if (!(old & 1))
		pm->pm_resident++;
	else if ((old & ATTR_ADDR_MASK) != (e & ATTR_ADDR_MASK)) {
		/*
		 * Break before make: other threads of the process may be
		 * using the old translation on other CPUs right now.
		 */
		*pte = 0;
		dsb_ish();
		pmap_tlb_flush_va(pm, va);
	}
	*pte = e;
	dsb_ish();
	if (old & 1)
		pmap_tlb_flush_va(pm, va);
	if (prot & PROT_EXEC) {
		/* I/D coherence for freshly written code */
		vaddr_t k = PHYS_TO_DMAP(pa);
		dcache_wb_poc(k, PAGE_SIZE);
		__asm volatile("ic ialluis; dsb ish; isb" ::: "memory");
	}
	return 0;
}

void
pmap_remove(pmap_t pm, vaddr_t sva, vaddr_t eva)
{
	for (vaddr_t va = sva; va < eva; va += PAGE_SIZE) {
		uint64_t *pte = pte_walk(pm->pm_l1, va, 0);
		if (pte == NULL) {
			/* skip to next L2 boundary */
			va = (va | L2_OFFSET);
			continue;
		}
		if (*pte & 1) {
			KASSERT(!pmap_is_shared(pm, va));
			*pte = 0;
			pm->pm_resident--;
			dsb_ish();
			pmap_tlb_flush_va(pm, va);
		}
	}
}

int
pmap_extract(pmap_t pm, vaddr_t va, paddr_t *pa)
{
	uint64_t *pte;
	int there;

	/* the table may be changing hands (pmap_unshare) */
	spin_lock(&pm->pm_lock);
	pte = pmap_pte(pm, va);
	there = pte != NULL && (*pte & 1);
	if (there)
		*pa = (*pte & ATTR_ADDR_MASK) | (va & PAGE_MASK);
	spin_unlock(&pm->pm_lock);
	return there;
}

void
pmap_tlb_flush_va(pmap_t pm, vaddr_t va)
{
	uint64_t arg = ((uint64_t)pm->pm_asid << 48) | (va >> 12);
	__asm volatile("dsb ishst; tlbi vae1is, %0; dsb ish; isb"
	    :: "r"(arg) : "memory");
}

void
pmap_tlb_flush_asid(pmap_t pm)
{
	uint64_t arg = (uint64_t)pm->pm_asid << 48;
	__asm volatile("dsb ishst; tlbi aside1is, %0; dsb ish; isb"
	    :: "r"(arg) : "memory");
}

/*
 * ASIDs are handed out per generation.  When they run out, a new
 * generation starts with a full TLB flush; the pmaps live on other CPUs
 * at that moment keep their ASIDs (reserved), because those CPUs keep
 * running with them in TTBR0 and must not share them with a newcomer.
 * Threads of one process run on several CPUs with the same ASID.
 * asid_lock orders it all (callers may hold sched_lock).
 */
static struct spinlock asid_lock;

static void
asid_alloc(pmap_t pm)
{
	static uint8_t reserved[MAXASID];
	struct cpu_info *ci;
	pmap_t opm;

again:
	/* past the ones still in use since the last generation */
	while (asid_next < MAXASID && reserved[asid_next])
		asid_next++;
	if (asid_next >= MAXASID) {
		asid_gen++;
		asid_next = 1;
		memset(reserved, 0, sizeof(reserved));
		for (int i = 0; i < ncpus; i++) {
			ci = &cpu_info[i];
			if (ci == curcpu() || (opm = ci->ci_curpm) == NULL)
				continue;
			opm->pm_asid_gen = asid_gen;
			reserved[opm->pm_asid] = 1;
		}
		__asm volatile("dsb ishst; tlbi vmalle1is; dsb ish; isb"
		    ::: "memory");
		if (pm->pm_asid_gen == asid_gen)
			return;		/* live elsewhere: kept its ASID */
		goto again;
	}
	pm->pm_asid = asid_next++;
	pm->pm_asid_gen = asid_gen;
}

void
pmap_activate(pmap_t pm)
{
	uint64_t tcr;

	spin_lock(&asid_lock);
	/* a thread of the same process: a new generation left its ASID alone */
	if (curcpu()->ci_curpm != pm) {
		if (pm->pm_asid_gen != asid_gen)
			asid_alloc(pm);
		curcpu()->ci_curpm = pm;
		WRITE_SPECIALREG(ttbr0_el1,
		    pm->pm_l1pa | ((uint64_t)pm->pm_asid << 48));
		tcr = READ_SPECIALREG(tcr_el1);
		if (tcr & (1ULL << 7))
			WRITE_SPECIALREG(tcr_el1, tcr & ~(1ULL << 7));
		isb();
	}
	spin_unlock(&asid_lock);
}

/*
 * No user address space on this CPU: EPD0 stops TTBR0 walks, so
 * speculation cannot pull entries from tables that are being freed.
 */
void
pmap_deactivate(void)
{
	uint64_t s = intr_disable();
	struct cpu_info *ci = curcpu();

	if (ci->ci_curpm == NULL &&
	    (READ_SPECIALREG(tcr_el1) & (1ULL << 7))) {
		intr_restore(s);
		return;
	}
	spin_lock(&asid_lock);
	ci->ci_curpm = NULL;
	WRITE_SPECIALREG(tcr_el1, READ_SPECIALREG(tcr_el1) | (1ULL << 7));
	WRITE_SPECIALREG(ttbr0_el1, 0);
	isb();
	spin_unlock(&asid_lock);
	intr_restore(s);
}
