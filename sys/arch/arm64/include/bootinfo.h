/*
 * Hand-off from stand/efiboot to the kernel.
 *
 * The loader builds the first page tables, exits boot services and jumps
 * to the kernel with the MMU on and this structure's physical address in
 * x0.  Everything here is physical unless noted.
 */
#ifndef _MACHINE_BOOTINFO_H_
#define _MACHINE_BOOTINFO_H_

#define BI_TTBR1	48	/* offsets for locore.S */
#define BI_TTBR0	56

#ifndef __ASSEMBLER__
#include <sys/param.h>
#endif

#define BOOTINFO_MAGIC	0x51424f4f54494e46	/* "QBOOTINF" */
#define BOOTINFO_VERSION 1

#define BI_MAXMEM	128
#define BI_CMDLINE	512

/* Kernel virtual layout (39-bit VA, 4K granule, TTBR1). */
#define VM_MIN_KERNEL_ADDRESS	0xffffff8000000000
#define DMAP_BASE		0xffffff8000000000	/* PA + DMAP_BASE */
#define DMAP_SIZE		0x0000004000000000	/* 256 GiB */
#define KERNBASE		0xffffffc000000000	/* kernel image */
#define DEVMAP_BASE		0xffffffe000000000	/* MMIO window */
#define DEVMAP_SIZE		0x0000001000000000

#define PHYS_TO_DMAP(pa)	((vaddr_t)(pa) + DMAP_BASE)
#define DMAP_TO_PHYS(va)	((paddr_t)(va) - DMAP_BASE)

#ifndef __ASSEMBLER__
struct bi_mem {
	uint64_t	start;
	uint64_t	size;
	uint32_t	type;		/* BI_MEM_* */
	uint32_t	pad;
};

#define BI_MEM_FREE	1	/* usable by the kernel */
#define BI_MEM_KERNEL	2	/* kernel image, tables, bootinfo */
#define BI_MEM_RESERVED	3	/* firmware runtime, ACPI NVS, ... */

struct bootinfo {
	uint64_t	bi_magic;
	uint32_t	bi_version;
	uint32_t	bi_nmem;
	uint64_t	bi_kern_pa;	/* kernel load address (2M aligned) */
	uint64_t	bi_kern_size;	/* bytes mapped at KERNBASE */
	uint64_t	bi_fdt_pa;	/* flattened device tree or 0 */
	uint64_t	bi_fdt_size;
	uint64_t	bi_ttbr1;	/* loader-built kernel tables */
	uint64_t	bi_ttbr0;	/* identity map of the image */
	uint64_t	bi_ptpool_pa;	/* spare zeroed table pages */
	uint64_t	bi_ptpool_npages;
	uint64_t	bi_efi_systab;	/* EFI system table (runtime) */
	uint64_t	bi_entry_el;	/* exception level at loader entry */
	char		bi_cmdline[BI_CMDLINE];
	struct bi_mem	bi_mem[BI_MAXMEM];
};

_Static_assert(offsetof(struct bootinfo, bi_ttbr1) == BI_TTBR1, "BI_TTBR1");
_Static_assert(offsetof(struct bootinfo, bi_ttbr0) == BI_TTBR0, "BI_TTBR0");
#endif /* !__ASSEMBLER__ */

#endif
