/* unoq: libc names for Arm Optimized Routines (aor/README.unoq). */
#include "aor/strrchr.S"

	.text
	.globl	strrchr
	.type	strrchr,%function
	.set	strrchr, __strrchr_aarch64
	.globl	_libc_strrchr
	.hidden	_libc_strrchr
	.set	_libc_strrchr, __strrchr_aarch64
	.weak	rindex
	.type	rindex,%function
	.set	rindex, __strrchr_aarch64
