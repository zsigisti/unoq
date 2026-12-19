/* unoq: libc names for Arm Optimized Routines (aor/README.unoq). */
#include "aor/strcmp.S"

	.text
	.globl	strcmp
	.type	strcmp,%function
	.set	strcmp, __strcmp_aarch64
	.globl	_libc_strcmp
	.hidden	_libc_strcmp
	.set	_libc_strcmp, __strcmp_aarch64
