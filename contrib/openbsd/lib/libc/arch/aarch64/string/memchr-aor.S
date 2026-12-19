/* unoq: libc names for Arm Optimized Routines (aor/README.unoq). */
#include "aor/memchr.S"

	.text
	.globl	memchr
	.type	memchr,%function
	.set	memchr, __memchr_aarch64
	.globl	_libc_memchr
	.hidden	_libc_memchr
	.set	_libc_memchr, __memchr_aarch64
