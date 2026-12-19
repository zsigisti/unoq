/*
 * Kernel memcpy/memmove/memset: Arm Optimized Routines, general
 * registers only (the kernel is built -mgeneral-regs-only and does not
 * save user FP/SIMD state on entry).  Sources and license:
 * contrib/openbsd/lib/libc/arch/aarch64/string/aor/README.unoq
 */
#define WANT_GNU_PROPERTY 0
#include "../../../contrib/openbsd/lib/libc/arch/aarch64/string/aor/memcpy.S"
#include "../../../contrib/openbsd/lib/libc/arch/aarch64/string/aor/memset-scalar.S"

	.text
	.globl	memcpy
	.type	memcpy,%function
	.set	memcpy, __memcpy_aarch64
	.globl	memmove
	.type	memmove,%function
	.set	memmove, __memcpy_aarch64
	.globl	memset
	.type	memset,%function
	.set	memset, __memset_scalar
