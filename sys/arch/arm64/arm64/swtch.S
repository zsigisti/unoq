/*
 * Context switch and FP state helpers.
 *
 * switch_stack(uint64_t *oldsp, uint64_t newsp): push callee-saved
 * registers, store SP in *oldsp, load newsp, pop, return into the new
 * thread.  A fresh thread's stack holds a frame whose x30 points at
 * proc_trampoline, with x19 = function and x20 = argument.
 */
	.arch	armv8-a+fp+simd
	.text

	.globl	switch_stack
switch_stack:
	sub	sp, sp, #(12 * 8)
	stp	x19, x20, [sp, #(0 * 8)]
	stp	x21, x22, [sp, #(2 * 8)]
	stp	x23, x24, [sp, #(4 * 8)]
	stp	x25, x26, [sp, #(6 * 8)]
	stp	x27, x28, [sp, #(8 * 8)]
	stp	x29, x30, [sp, #(10 * 8)]
	mov	x2, sp
	str	x2, [x0]
	mov	sp, x1
	ldp	x19, x20, [sp, #(0 * 8)]
	ldp	x21, x22, [sp, #(2 * 8)]
	ldp	x23, x24, [sp, #(4 * 8)]
	ldp	x25, x26, [sp, #(6 * 8)]
	ldp	x27, x28, [sp, #(8 * 8)]
	ldp	x29, x30, [sp, #(10 * 8)]
	add	sp, sp, #(12 * 8)
	ret

	.globl	proc_trampoline
proc_trampoline:
	bl	sched_trampoline_unlock	/* drop sched_lock held across switch */
	mov	x0, x20
	blr	x19
	/* a user process returns here with SP at its trapframe */
	b	exception_return

	.globl	fpu_save
fpu_save:
	stp	q0, q1, [x0, #(0 * 32)]
	stp	q2, q3, [x0, #(1 * 32)]
	stp	q4, q5, [x0, #(2 * 32)]
	stp	q6, q7, [x0, #(3 * 32)]
	stp	q8, q9, [x0, #(4 * 32)]
	stp	q10, q11, [x0, #(5 * 32)]
	stp	q12, q13, [x0, #(6 * 32)]
	stp	q14, q15, [x0, #(7 * 32)]
	stp	q16, q17, [x0, #(8 * 32)]
	stp	q18, q19, [x0, #(9 * 32)]
	stp	q20, q21, [x0, #(10 * 32)]
	stp	q22, q23, [x0, #(11 * 32)]
	stp	q24, q25, [x0, #(12 * 32)]
	stp	q26, q27, [x0, #(13 * 32)]
	stp	q28, q29, [x0, #(14 * 32)]
	stp	q30, q31, [x0, #(15 * 32)]
	mrs	x1, fpsr
	mrs	x2, fpcr
	add	x3, x0, #(16 * 32)
	stp	w1, w2, [x3]
	ret

	.globl	fpu_load
fpu_load:
	ldp	q0, q1, [x0, #(0 * 32)]
	ldp	q2, q3, [x0, #(1 * 32)]
	ldp	q4, q5, [x0, #(2 * 32)]
	ldp	q6, q7, [x0, #(3 * 32)]
	ldp	q8, q9, [x0, #(4 * 32)]
	ldp	q10, q11, [x0, #(5 * 32)]
	ldp	q12, q13, [x0, #(6 * 32)]
	ldp	q14, q15, [x0, #(7 * 32)]
	ldp	q16, q17, [x0, #(8 * 32)]
	ldp	q18, q19, [x0, #(9 * 32)]
	ldp	q20, q21, [x0, #(10 * 32)]
	ldp	q22, q23, [x0, #(11 * 32)]
	ldp	q24, q25, [x0, #(12 * 32)]
	ldp	q26, q27, [x0, #(13 * 32)]
	ldp	q28, q29, [x0, #(14 * 32)]
	ldp	q30, q31, [x0, #(15 * 32)]
	add	x3, x0, #(16 * 32)
	ldp	w1, w2, [x3]
	msr	fpsr, x1
	msr	fpcr, x2
	ret

/*
 * int cpu_powerdown(uint64_t state, paddr_t entry, uint64_t cpu, int hvc)
 *
 * PSCI CPU_SUSPEND into a state that takes this core's power away.  What
 * the core knows goes on the stack.  An interrupt switches it on again: it
 * starts at entry (mpresume in locore.S: MMU off, as at boot) and comes
 * back here as cpu_resumed, which returns 1 to the caller.  When an
 * interrupt was there first the call simply returns 0, and when the
 * firmware turns the request down, a negative number.  Interrupts are off; the caller restores the
 * interrupt controller's and the timer's registers.
 */
	.globl	cpu_powerdown
cpu_powerdown:
	sub	sp, sp, #(20 * 8)
	stp	x19, x20, [sp, #(0 * 8)]
	stp	x21, x22, [sp, #(2 * 8)]
	stp	x23, x24, [sp, #(4 * 8)]
	stp	x25, x26, [sp, #(6 * 8)]
	stp	x27, x28, [sp, #(8 * 8)]
	stp	x29, x30, [sp, #(10 * 8)]
	mrs	x9, tpidr_el1
	mrs	x10, tcr_el1
	stp	x9, x10, [sp, #(12 * 8)]
	mrs	x9, ttbr0_el1
	mrs	x10, sctlr_el1
	stp	x9, x10, [sp, #(14 * 8)]
	mrs	x9, cntkctl_el1
	mrs	x10, daif
	stp	x9, x10, [sp, #(16 * 8)]
	mrs	x9, tpidr_el0
	mrs	x10, sp_el0		/* curproc */
	stp	x9, x10, [sp, #(18 * 8)]
	adrp	x9, resume_sp
	add	x9, x9, :lo12:resume_sp
	mov	x10, sp
	str	x10, [x9, x2, lsl #3]
	mov	x4, x3
	mov	x3, x2			/* back in x0 at entry */
	mov	x2, x1
	mov	x1, x0
	ldr	x0, =0xc4000001		/* CPU_SUSPEND */
	cbnz	x4, 1f
	smc	#0
	b	2f
1:	hvc	#0
2:	ldr	x30, [sp, #(11 * 8)]	/* the rest has survived the call */
	add	sp, sp, #(20 * 8)
	ret

	.globl	cpu_resumed
cpu_resumed:
	adrp	x9, resume_sp
	add	x9, x9, :lo12:resume_sp
	ldr	x9, [x9, x19, lsl #3]
	mov	sp, x9
	ldp	x9, x10, [sp, #(12 * 8)]
	msr	tpidr_el1, x9
	msr	tcr_el1, x10
	isb
	ldp	x9, x10, [sp, #(14 * 8)]
	msr	ttbr0_el1, x9		/* the identity map goes */
	msr	sctlr_el1, x10
	isb
	tlbi	vmalle1
	dsb	nsh
	isb
	adrp	x9, exception_vectors
	add	x9, x9, :lo12:exception_vectors
	msr	vbar_el1, x9
	ldp	x9, x10, [sp, #(16 * 8)]
	msr	cntkctl_el1, x9
	isb
	msr	daif, x10
	ldp	x9, x10, [sp, #(18 * 8)]
	msr	tpidr_el0, x9
	msr	sp_el0, x10
	ldp	x19, x20, [sp, #(0 * 8)]
	ldp	x21, x22, [sp, #(2 * 8)]
	ldp	x23, x24, [sp, #(4 * 8)]
	ldp	x25, x26, [sp, #(6 * 8)]
	ldp	x27, x28, [sp, #(8 * 8)]
	ldp	x29, x30, [sp, #(10 * 8)]
	add	sp, sp, #(20 * 8)
	mov	x0, #1
	ret

	.bss
	.balign	8
resume_sp:	.space	8 * 8		/* MAXCPUS */
