/* unoq: libc names for Arm Optimized Routines (aor/README.unoq). */
#include "aor/strchr.S"

	.text
	.globl	strchr
	.type	strchr,%function
	.set	strchr, __strchr_aarch64
	.globl	_libc_strchr
	.hidden	_libc_strchr
	.set	_libc_strchr, __strchr_aarch64
	.weak	index
	.type	index,%function
	.set	index, __strchr_aarch64
