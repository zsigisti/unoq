/* unoq: libc names for Arm Optimized Routines (aor/README.unoq). */
#include "aor/memset.S"

	.text
	.globl	memset
	.protected memset
	.type	memset,%function
	.set	memset, __memset_aarch64

/* void bzero(void *b, size_t len) */
	.p2align 4
	.weak	bzero
	.type	bzero,%function
bzero:
	.globl	_libc_bzero
	.hidden	_libc_bzero
_libc_bzero:
	hint	34
	mov	x2, x1
	mov	w1, #0
	b	__memset_aarch64
	.size	bzero, .-bzero
