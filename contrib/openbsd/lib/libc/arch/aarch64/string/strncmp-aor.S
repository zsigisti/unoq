/* unoq: libc names for Arm Optimized Routines (aor/README.unoq). */
#include "aor/strncmp.S"

	.text
	.globl	strncmp
	.type	strncmp,%function
	.set	strncmp, __strncmp_aarch64
	.globl	_libc_strncmp
	.hidden	_libc_strncmp
	.set	_libc_strncmp, __strncmp_aarch64
