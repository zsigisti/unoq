/* AArch64 VMSAv8-64 translation table definitions, 4K granule, 39-bit VA. */
#ifndef _MACHINE_PTE_H_
#define _MACHINE_PTE_H_

#ifdef __ASSEMBLER__
#define _U(x)	x
#else
#define _U(x)	x##ULL
#endif

#define PAGE_SHIFT	12
#define PAGE_SIZE	(_U(1) << PAGE_SHIFT)
#define PAGE_MASK	(PAGE_SIZE - 1)

#define L1_SHIFT	30
#define L2_SHIFT	21
#define L3_SHIFT	12
#define L1_SIZE		(_U(1) << L1_SHIFT)
#define L2_SIZE		(_U(1) << L2_SHIFT)
#define L2_OFFSET	(L2_SIZE - 1)
#define Ln_ENTRIES	512
#define Ln_ADDR_MASK	(Ln_ENTRIES - 1)

#define ATTR_DESCR_MASK	_U(3)
#define L1_TABLE	_U(3)
#define L1_BLOCK	_U(1)
#define L2_TABLE	_U(3)
#define L2_BLOCK	_U(1)
#define L3_PAGE		_U(3)

#define ATTR_ADDR_MASK	_U(0x0000fffffffff000)
#define ATTR_IDX(x)	((uint64_t)(x) << 2)
#define ATTR_NS		(_U(1) << 5)
#define ATTR_AP_KRW	(_U(0) << 6)
#define ATTR_AP_URW	(_U(1) << 6)
#define ATTR_AP_KRO	(_U(2) << 6)
#define ATTR_AP_URO	(_U(3) << 6)
#define ATTR_AP_MASK	(_U(3) << 6)
#define ATTR_SH_IS	(_U(3) << 8)
#define ATTR_AF		(_U(1) << 10)
#define ATTR_nG		(_U(1) << 11)
#define ATTR_PXN	(_U(1) << 53)
#define ATTR_UXN	(_U(1) << 54)
#define ATTR_SW_COW	(_U(1) << 55)	/* software: copy-on-write */
#define ATTR_SW_WIRED	(_U(1) << 56)
/* software: unchanged since it was read from its file (droppable) */
#define ATTR_SW_FCLEAN	(_U(1) << 57)

/*
 * L2 table entry: no writes through this table (APTable[1]), whatever its
 * L3 entries say.  Set on the page tables fork shares (pmap_share).
 */
#define L2_TBL_SHARED	(_U(1) << 62)

/* MAIR_EL1 slots */
#define MAIR_IDX_DEVICE	0	/* Device-nGnRE */
#define MAIR_IDX_WB	1	/* Normal, inner/outer write-back */
#define MAIR_IDX_NC	2	/* Normal non-cacheable */
#define MAIR_IDX_STRONG	3	/* Device-nGnRnE */
#define MAIR_VALUE	_U(0x00000000000044ff04)

#endif
