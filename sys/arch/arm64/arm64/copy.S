/*
 * User copies with unprivileged loads/stores (ldtr/sttr), so EL0
 * permissions apply even though we run at EL1.  x3 points at
 * curproc->p_onfault; a fault resumes at the recovery label with
 * x0 = EFAULT (set by uvm_fault_trap).
 */
	.text

/*
 * int _copyin(const void *u, void *k, size_t len, vaddr_t *onfault)
 * 32 bytes per loop, then 8, then single bytes.  User memory is always
 * Normal memory, so unaligned ldtr/sttr are fine; a fault anywhere
 * returns EFAULT (the caller treats a partial copy as failed).
 */
	.globl	_copyin
_copyin:
	adr	x4, 9f
	str	x4, [x3]
	cmp	x2, #32
	b.lo	3f
1:	ldtr	x5, [x0]
	ldtr	x6, [x0, #8]
	ldtr	x7, [x0, #16]
	ldtr	x8, [x0, #24]
	add	x0, x0, #32
	sub	x2, x2, #32
	stp	x5, x6, [x1]
	stp	x7, x8, [x1, #16]
	add	x1, x1, #32
	cmp	x2, #32
	b.hs	1b
3:	cmp	x2, #8
	b.lo	4f
	ldtr	x5, [x0]
	add	x0, x0, #8
	sub	x2, x2, #8
	str	x5, [x1], #8
	b	3b
4:	cbz	x2, 2f
5:	ldtrb	w5, [x0]
	strb	w5, [x1], #1
	add	x0, x0, #1
	subs	x2, x2, #1
	b.ne	5b
2:	str	xzr, [x3]
	mov	x0, #0
9:	ret

/* int _copyout(const void *k, void *u, size_t len, vaddr_t *onfault) */
	.globl	_copyout
_copyout:
	adr	x4, 9f
	str	x4, [x3]
	cmp	x2, #32
	b.lo	3f
1:	ldp	x5, x6, [x0]
	ldp	x7, x8, [x0, #16]
	add	x0, x0, #32
	sub	x2, x2, #32
	sttr	x5, [x1]
	sttr	x6, [x1, #8]
	sttr	x7, [x1, #16]
	sttr	x8, [x1, #24]
	add	x1, x1, #32
	cmp	x2, #32
	b.hs	1b
3:	cmp	x2, #8
	b.lo	4f
	ldr	x5, [x0], #8
	sttr	x5, [x1]
	add	x1, x1, #8
	sub	x2, x2, #8
	b	3b
4:	cbz	x2, 2f
5:	ldrb	w5, [x0], #1
	sttrb	w5, [x1]
	add	x1, x1, #1
	subs	x2, x2, #1
	b.ne	5b
2:	str	xzr, [x3]
	mov	x0, #0
9:	ret

/*
 * int _copyinstr(const void *u, void *k, size_t len, size_t *done,
 *     vaddr_t *onfault)
 * Returns ENAMETOOLONG (63) if no NUL within len.
 */
	.globl	_copyinstr
_copyinstr:
	adr	x5, 9f
	str	x5, [x4]
	mov	x6, #0
	cbz	x2, 3f
1:	ldtrb	w5, [x0]
	strb	w5, [x1], #1
	add	x0, x0, #1
	add	x6, x6, #1
	cbz	w5, 2f
	cmp	x6, x2
	b.lo	1b
3:	str	xzr, [x4]
	cbz	x3, 4f
	str	x6, [x3]
4:	mov	x0, #63
	ret
2:	str	xzr, [x4]
	cbz	x3, 5f
	str	x6, [x3]
5:	mov	x0, #0
9:	ret
