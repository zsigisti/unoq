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

/* Walk (and optionally build) to the L3 entry for va. */
static uint64_t *
pte_walk(uint64_t *l1, vaddr_t va, int create)
{
	uint64_t *l2, *l3;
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
		a |= (prot & PROT_WRITE) ? ATTR_AP_URW : ATTR_AP_URO;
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
 * only freed by pmap_destroy, so they stay once present.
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
			    ATTR_DESCR_MASK) == L2_TABLE)
				return;
			slot = &l2[i2];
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

	if (flags & PMAP_COW)
		e = (e & ~ATTR_AP_MASK) | ATTR_AP_URO | ATTR_SW_COW;
	if (flags & PMAP_FCLEAN)
		e = (e & ~ATTR_AP_MASK) | ATTR_AP_URO | ATTR_SW_FCLEAN;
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
	uint64_t *pte = pmap_pte(pm, va);

	if (pte == NULL || !(*pte & 1))
		return 0;
	*pa = (*pte & ATTR_ADDR_MASK) | (va & PAGE_MASK);
	return 1;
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
	}
	while (reserved[asid_next] && asid_next < MAXASID - 1)
		asid_next++;
	pm->pm_asid = asid_next++;
	pm->pm_asid_gen = asid_gen;
}

void
pmap_activate(pmap_t pm)
{
	spin_lock(&asid_lock);
	if (pm->pm_asid_gen != asid_gen)
		asid_alloc(pm);
	curcpu()->ci_curpm = pm;
	WRITE_SPECIALREG(ttbr0_el1, pm->pm_l1pa | ((uint64_t)pm->pm_asid << 48));
	WRITE_SPECIALREG(tcr_el1, READ_SPECIALREG(tcr_el1) & ~(1ULL << 7));
	isb();
	spin_unlock(&asid_lock);
}

/*
 * No user address space on this CPU: EPD0 stops TTBR0 walks, so
 * speculation cannot pull entries from tables that are being freed.
 */
void
pmap_deactivate(void)
{
	struct cpu_info *ci = curcpu();

	if (ci->ci_curpm == NULL &&
	    (READ_SPECIALREG(tcr_el1) & (1ULL << 7)))
		return;
	spin_lock(&asid_lock);
	ci->ci_curpm = NULL;
	WRITE_SPECIALREG(tcr_el1, READ_SPECIALREG(tcr_el1) | (1ULL << 7));
	WRITE_SPECIALREG(ttbr0_el1, 0);
	isb();
	spin_unlock(&asid_lock);
}
