/*
 * User copies with unprivileged loads/stores (ldtr/sttr), so EL0
 * permissions apply even though we run at EL1.  x3 points at
 * curproc->p_onfault; a fault resumes at the recovery label with
 * x0 = EFAULT (set by uvm_fault_trap).
 */
	.text

/* int _copyin(const void *u, void *k, size_t len, vaddr_t *onfault) */
	.globl	_copyin
_copyin:
	adr	x4, 9f
	str	x4, [x3]
	cbz	x2, 2f
1:	ldtrb	w5, [x0]
	strb	w5, [x1], #1
	add	x0, x0, #1
	subs	x2, x2, #1
	b.ne	1b
2:	str	xzr, [x3]
	mov	x0, #0
9:	ret

/* int _copyout(const void *k, void *u, size_t len, vaddr_t *onfault) */
	.globl	_copyout
_copyout:
	adr	x4, 9f
	str	x4, [x3]
	cbz	x2, 2f
1:	ldrb	w5, [x0], #1
	sttrb	w5, [x1]
	add	x1, x1, #1
	subs	x2, x2, #1
	b.ne	1b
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
