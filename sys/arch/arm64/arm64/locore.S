/*
 * Kernel entry.  efiboot calls _start at its *physical* address with
 * x0 = bootinfo PA, the firmware's identity-mapped MMU still on and the
 * image cleaned to PoC.  We drop to EL1 if needed, turn the MMU off,
 * install the loader's tables and jump to the linked (high) address.
 */
#include <machine/pte.h>
#include <machine/bootinfo.h>

#define SCTLR_M		(1 << 0)
#define SCTLR_C		(1 << 2)
#define SCTLR_SA	(1 << 3)
#define SCTLR_I		(1 << 12)
#define SCTLR_RES1	((1 << 11) | (1 << 20) | (1 << 22) | (1 << 23) | \
			 (1 << 28) | (1 << 29))
#define SCTLR_SPAN	(1 << 23)
#define SCTLR_DZE	(1 << 14)	/* EL0 may use dc zva (libc memset) */
#define SCTLR_UCT	(1 << 15)	/* EL0 may read ctr_el0 */
#define SCTLR_nTWI	(1 << 16)	/* EL0 may use wfi and wfe (spin loops) */
#define SCTLR_nTWE	(1 << 18)
#define SCTLR_UCI	(1 << 26)	/* EL0 may clean caches: JIT compilers */
#define SCTLR_EL0	(SCTLR_DZE | SCTLR_UCT | SCTLR_nTWI | SCTLR_nTWE | \
			 SCTLR_UCI)

/* TCR: 39-bit both halves, 4K, inner-shareable WB WA walks, 40-bit IPS */
#define TCR_VALUE	((25 << 0) | (1 << 8) | (1 << 10) | (3 << 12) | \
			 (0 << 14) | \
			 (25 << 16) | (1 << 24) | (1 << 26) | (3 << 28) | \
			 (2 << 30) | \
			 (2 << 32))

	.section .text.boot, "ax"
	.globl	_start
_start:
	mov	x19, x0			/* bootinfo PA */

	mrs	x1, CurrentEL
	lsr	x1, x1, #2
	cmp	x1, #2
	b.ne	1f

	/* EL2: turn its MMU off, make EL1 AArch64, drop down. */
	mrs	x1, sctlr_el2
	bic	x1, x1, #SCTLR_M
	bic	x1, x1, #SCTLR_C
	msr	sctlr_el2, x1
	isb
	mov	x1, #(1 << 31)		/* HCR_EL2.RW */
	msr	hcr_el2, x1
	mov	x1, #3
	msr	cnthctl_el2, x1		/* EL1 timer/counter access */
	msr	cntvoff_el2, xzr
	mov	x1, #0x33ff
	msr	cptr_el2, x1		/* no FP/SIMD traps */
	msr	hstr_el2, xzr
	mrs	x1, midr_el1
	msr	vpidr_el2, x1
	mrs	x1, mpidr_el1
	msr	vmpidr_el2, x1
	mov	x1, #0x3c5		/* EL1h, DAIF masked */
	msr	spsr_el2, x1
	adr	x1, 1f
	msr	elr_el2, x1
	eret
1:
	/* EL1: MMU and caches off (code and tables are at PoC). */
	mrs	x1, sctlr_el1
	bic	x1, x1, #SCTLR_M
	bic	x1, x1, #SCTLR_C
	msr	sctlr_el1, x1
	isb
	ic	iallu
	tlbi	vmalle1
	dsb	sy
	isb

	ldr	x2, =MAIR_VALUE
	msr	mair_el1, x2
	ldr	x2, =TCR_VALUE
	msr	tcr_el1, x2
	ldr	x2, [x19, #BI_TTBR1]
	msr	ttbr1_el1, x2
	ldr	x2, [x19, #BI_TTBR0]
	msr	ttbr0_el1, x2
	mov	x2, #(3 << 20)
	msr	cpacr_el1, x2		/* FP/SIMD on in EL1 and EL0 */
	msr	oslar_el1, xzr		/* debug OS lock off: ptrace single-step */
	msr	mdscr_el1, xzr
	isb

	ldr	x2, =(SCTLR_RES1 | SCTLR_M | SCTLR_C | SCTLR_SA | SCTLR_I | \
		    SCTLR_EL0)
	msr	sctlr_el1, x2
	isb

	ldr	x2, =virtual_entry
	br	x2

	.text
virtual_entry:
	adrp	x2, boot_stack_top
	add	x2, x2, :lo12:boot_stack_top
	mov	sp, x2
	adrp	x2, exception_vectors
	add	x2, x2, :lo12:exception_vectors
	msr	vbar_el1, x2
	isb
	mov	x0, x19
	bl	initarm
	b	.

	.bss
	.balign	16
	.globl	boot_stack
boot_stack:
	.space	65536		/* main() runs here until the scheduler */
	.globl	boot_stack_top
boot_stack_top:

/*
 * Secondary CPU entry (PSCI CPU_ON).  Runs at its physical address with
 * the MMU off; x0 = CPU index.  Same MMU setup as _start, using the
 * tables recorded in mp_ttbr0/mp_ttbr1, then jump high.
 */
	.section .text.boot, "ax"
	.globl	mpresume
mpresume:				/* cpu_powerdown() is over; x0: CPU */
	ldr	x20, =cpu_resumed
	b	2f
	.globl	mpentry
mpentry:
	ldr	x20, =mp_virtual
2:	mov	x19, x0
	mrs	x1, CurrentEL
	lsr	x1, x1, #2
	cmp	x1, #2
	b.ne	1f
	mov	x1, #(1 << 31)
	msr	hcr_el2, x1
	mov	x1, #3
	msr	cnthctl_el2, x1
	msr	cntvoff_el2, xzr
	mov	x1, #0x33ff
	msr	cptr_el2, x1
	msr	hstr_el2, xzr
	mrs	x1, midr_el1
	msr	vpidr_el2, x1
	mrs	x1, mpidr_el1
	msr	vmpidr_el2, x1
	mov	x1, #0x3c5
	msr	spsr_el2, x1
	adr	x1, 1f
	msr	elr_el2, x1
	eret
1:
	mrs	x1, sctlr_el1
	bic	x1, x1, #SCTLR_M
	bic	x1, x1, #SCTLR_C
	msr	sctlr_el1, x1
	isb
	ic	iallu
	tlbi	vmalle1
	dsb	sy
	isb
	ldr	x2, =MAIR_VALUE
	msr	mair_el1, x2
	ldr	x2, =TCR_VALUE
	msr	tcr_el1, x2
	adrp	x3, mp_ttbr1		/* PC-relative: physical address */
	add	x3, x3, :lo12:mp_ttbr1
	ldr	x2, [x3]
	msr	ttbr1_el1, x2
	adrp	x3, mp_ttbr0
	add	x3, x3, :lo12:mp_ttbr0
	ldr	x2, [x3]
	msr	ttbr0_el1, x2
	mov	x2, #(3 << 20)
	msr	cpacr_el1, x2
	msr	oslar_el1, xzr
	msr	mdscr_el1, xzr
	isb
	ldr	x2, =(SCTLR_RES1 | SCTLR_M | SCTLR_C | SCTLR_SA | SCTLR_I | \
		    SCTLR_EL0)
	msr	sctlr_el1, x2
	isb
	br	x20

	.text
mp_virtual:
	adrp	x2, mp_stack
	add	x2, x2, :lo12:mp_stack
	ldr	x2, [x2, x19, lsl #3]
	mov	sp, x2
	adrp	x2, exception_vectors
	add	x2, x2, :lo12:exception_vectors
	msr	vbar_el1, x2
	isb
	mov	x0, x19
	bl	cpu_start_secondary
	b	.

	.data
	.balign	8
	.globl	mp_ttbr0, mp_ttbr1, mp_stack
mp_ttbr0:	.quad	0
mp_ttbr1:	.quad	0
mp_stack:	.space	8 * 8		/* MAXCPUS */
