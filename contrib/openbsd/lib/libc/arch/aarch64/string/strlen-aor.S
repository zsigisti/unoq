/* unoq: libc names for Arm Optimized Routines (aor/README.unoq). */
#include "aor/strlen.S"

	.text
	.globl	strlen
	.protected strlen
	.type	strlen,%function
	.set	strlen, __strlen_aarch64
