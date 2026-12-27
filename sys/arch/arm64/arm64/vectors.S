/*
 * Exception vectors.  Every entry builds a struct trapframe on the
 * current kernel stack (SP_EL1) and calls into trap.c.  User entries come
 * in on the thread's kernel stack, whose top is the trapframe.
 */
#include <machine/frame.h>

.macro	SAVE
	sub	sp, sp, #TF_SIZE
	stp	x0, x1, [sp, #(TF_X + 0 * 8)]
	stp	x2, x3, [sp, #(TF_X + 2 * 8)]
	stp	x4, x5, [sp, #(TF_X + 4 * 8)]
	stp	x6, x7, [sp, #(TF_X + 6 * 8)]
	stp	x8, x9, [sp, #(TF_X + 8 * 8)]
	stp	x10, x11, [sp, #(TF_X + 10 * 8)]
	stp	x12, x13, [sp, #(TF_X + 12 * 8)]
	stp	x14, x15, [sp, #(TF_X + 14 * 8)]
	stp	x16, x17, [sp, #(TF_X + 16 * 8)]
	stp	x18, x19, [sp, #(TF_X + 18 * 8)]
	stp	x20, x21, [sp, #(TF_X + 20 * 8)]
	stp	x22, x23, [sp, #(TF_X + 22 * 8)]
	stp	x24, x25, [sp, #(TF_X + 24 * 8)]
	stp	x26, x27, [sp, #(TF_X + 26 * 8)]
	stp	x28, x29, [sp, #(TF_X + 28 * 8)]
	mrs	x0, spsr_el1
	and	x1, x0, #0xf
	cbz	x1, 1f
	add	x1, sp, #TF_SIZE	/* kernel: SP before the exception */
	b	2f
1:	mrs	x1, sp_el0
	mrs	x2, tpidr_el1		/* the kernel keeps curproc there */
	ldr	x2, [x2, #CI_CURPROC]
	msr	sp_el0, x2
2:	stp	x30, x1, [sp, #TF_LR]
	mrs	x1, elr_el1
	stp	x1, x0, [sp, #TF_ELR]
	mrs	x0, esr_el1
	mrs	x1, far_el1
	stp	x0, x1, [sp, #TF_ESR]
	mov	x29, xzr
.endm

	.globl	exception_return
	.text
exception_return:
	msr	daifset, #3
user_return:			/* userret() has left them off */
	ldp	x0, x1, [sp, #TF_ELR]	/* elr, spsr */
	msr	elr_el1, x0
	msr	spsr_el1, x1
	and	x1, x1, #0xf
	cbnz	x1, 1f
	ldr	x0, [sp, #TF_SP]
	msr	sp_el0, x0
1:	ldp	x2, x3, [sp, #(TF_X + 2 * 8)]
	ldp	x4, x5, [sp, #(TF_X + 4 * 8)]
	ldp	x6, x7, [sp, #(TF_X + 6 * 8)]
	ldp	x8, x9, [sp, #(TF_X + 8 * 8)]
	ldp	x10, x11, [sp, #(TF_X + 10 * 8)]
	ldp	x12, x13, [sp, #(TF_X + 12 * 8)]
	ldp	x14, x15, [sp, #(TF_X + 14 * 8)]
	ldp	x16, x17, [sp, #(TF_X + 16 * 8)]
	ldp	x18, x19, [sp, #(TF_X + 18 * 8)]
	ldp	x20, x21, [sp, #(TF_X + 20 * 8)]
	ldp	x22, x23, [sp, #(TF_X + 22 * 8)]
	ldp	x24, x25, [sp, #(TF_X + 24 * 8)]
	ldp	x26, x27, [sp, #(TF_X + 26 * 8)]
	ldp	x28, x29, [sp, #(TF_X + 28 * 8)]
	ldr	x30, [sp, #TF_LR]
	ldp	x0, x1, [sp, #(TF_X + 0 * 8)]
	add	sp, sp, #TF_SIZE
	eret
	dsb	nsh
	isb

.macro	ENTRY_STUB name handler return
	.text
	.balign	16
\name:
	SAVE
	mov	x0, sp
	bl	\handler
	b	\return
.endm

.macro	BAD_STUB name kind
	.text
	.balign	16
\name:
	SAVE
	mov	x0, sp
	mov	x1, #\kind
	bl	trap_bad
	b	.
.endm

	ENTRY_STUB	el1_sync, trap_el1_sync, exception_return
	ENTRY_STUB	el1_irq, trap_irq, exception_return
	ENTRY_STUB	el0_sync, trap_el0_sync, user_return
	ENTRY_STUB	el0_irq, trap_irq_user, user_return
	BAD_STUB	bad0, 0
	BAD_STUB	bad1, 1
	BAD_STUB	bad2, 2
	BAD_STUB	bad3, 3
	BAD_STUB	bad7, 7
	BAD_STUB	bad11, 11
	BAD_STUB	bad12, 12

.macro	VEC target
	.balign	0x80
	b	\target
.endm

	.text
	.balign	0x800
	.globl	exception_vectors
exception_vectors:
	VEC	bad0		/* EL1t sync */
	VEC	bad1		/* EL1t irq */
	VEC	bad2		/* EL1t fiq */
	VEC	bad3		/* EL1t serror */
	VEC	el1_sync	/* EL1h sync */
	VEC	el1_irq		/* EL1h irq */
	VEC	el1_irq		/* EL1h fiq */
	VEC	bad7		/* EL1h serror */
	VEC	el0_sync	/* EL0 64-bit sync */
	VEC	el0_irq		/* EL0 irq */
	VEC	el0_irq		/* EL0 fiq */
	VEC	bad11		/* EL0 serror */
	VEC	bad12		/* EL0 32-bit: unsupported */
	VEC	bad12
	VEC	bad12
	VEC	bad12
