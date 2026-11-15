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
