/* unoq: libc names for Arm Optimized Routines (aor/README.unoq). */
#include "aor/memcmp.S"

	.text
	.globl	memcmp
	.type	memcmp,%function
	.set	memcmp, __memcmp_aarch64
	.globl	_libc_memcmp
	.hidden	_libc_memcmp
	.set	_libc_memcmp, __memcmp_aarch64
	.weak	bcmp
	.type	bcmp,%function
	.set	bcmp, __memcmp_aarch64
	.globl	_libc_bcmp
	.hidden	_libc_bcmp
	.set	_libc_bcmp, __memcmp_aarch64
