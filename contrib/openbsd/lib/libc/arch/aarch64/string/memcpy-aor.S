/* unoq: libc names for Arm Optimized Routines (aor/README.unoq). */
#include "aor/memcpy.S"

	.text
	.globl	memcpy
	.protected memcpy
	.type	memcpy,%function
	.set	memcpy, __memcpy_aarch64
	.globl	memmove
	.protected memmove
	.type	memmove,%function
	.set	memmove, __memcpy_aarch64

/* void bcopy(const void *src, void *dst, size_t len) */
	.p2align 4
	.weak	bcopy
	.type	bcopy,%function
bcopy:
	.globl	_libc_bcopy
	.hidden	_libc_bcopy
_libc_bcopy:
	hint	34
	mov	x3, x0
	mov	x0, x1
	mov	x1, x3
	b	__memcpy_aarch64
	.size	bcopy, .-bcopy
