/*
 * Signal trampoline, copied into one shared page mapped at SIGCODE_VA.
 * On entry: x0-x2 = handler args, lr = handler, sp = struct sigframe.
 * Syscalls return 8 bytes past the svc (OpenBSD convention), hence the
 * dsb/isb padding.
 */
	.section .rodata
	.balign	16
	.globl	sigcode
sigcode:
	blr	x30
	add	x0, sp, #8		/* &sf_sc */
	mov	x8, #103		/* SYS_sigreturn */
	svc	#0
	dsb	nsh
	isb
	mov	x0, #139
	mov	x8, #1			/* SYS_exit: sigreturn failed */
	svc	#0
	dsb	nsh
	isb
	.globl	esigcode
esigcode:
