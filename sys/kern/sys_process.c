/*
 * ptrace(2), OpenBSD's ABI on unoq's own process code.
 *
 * A traced process (PS_TRACED) stops at every signal but SIGKILL: the
 * thread taking it calls proc_stop() from cursig(), which wakes the
 * tracer (its parent while traced) and parks every thread.  wait4()
 * reports traced children's stops without WUNTRACED.  PT_CONTINUE /
 * PT_STEP / PT_DETACH resume it, delivering the signal the tracer names
 * (ps_ptsig; 0 drops it).  exec of a traced process posts SIGTRAP, so the
 * tracer sees the new image before its first instruction.
 *
 * Registers come from the stopped thread's trapframe (user registers)
 * and pcb (FP/SIMD, saved at every context switch).  Memory goes through
 * the target's page tables and the DMAP; writes to pages the target may
 * share (copy-on-write after fork, or read-only text) get a private copy
 * first, so a breakpoint never leaks into another process.  Single-step:
 * MDSCR_EL1.SS is on at all times (cpu_debug_init); a thread steps only
 * when its saved SPSR has SS set, and the step exception becomes SIGTRAP.
 */
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/malloc.h>
#include <sys/ptrace.h>
#include <sys/uio.h>
#include <sys/signal.h>
#include <sys/mman.h>
#include <sys/unistd.h>
#include <machine/reg.h>
#include <machine/cpu.h>
#include <machine/cpufunc.h>
#include <machine/pmap.h>
#include <uvm/uvm_extern.h>
#include <uvm/uvm_page.h>

#define PSR_SS		(1ULL << 21)	/* software step pending */

void	process_resume(struct process *);	/* kern_sig.c */

/* the stopped thread whose state a request reads or writes (ps_mtx held) */
static struct proc *
tr_thread(struct process *tr, pid_t tid)
{
	struct proc *t;

	MUTEX_ASSERT_LOCKED(&tr->ps_mtx);
	if (tid == 0 || tid == tr->ps_pid)
		return tr->ps_mainproc ? tr->ps_mainproc :
		    TAILQ_FIRST(&tr->ps_threads);
	TAILQ_FOREACH(t, &tr->ps_threads, p_thr_link)
		if (t->p_tid == tid)
			return t;
	return NULL;
}

/* proctree_mtx held */
void
process_reparent(struct process *child, struct process *parent)
{
	PROCTREE_ASSERT();
	if (child->ps_pptr == parent)
		return;
	LIST_REMOVE(child, ps_sibling);
	LIST_INSERT_HEAD(&parent->ps_children, child, ps_sibling);
	child->ps_pptr = parent;
}

/* stop tracing: back to the original parent (init if it is gone) */
void
process_untrace(struct process *tr)
{
	struct process *op = tr->ps_opptr;

	PSFLAG_CLR(tr, PS_TRACED);
	tr->ps_ptsig = 0;
	if (op == NULL || (op->ps_flags & (PS_ZOMBIE | PS_EXITING)))
		op = initprocess;
	process_reparent(tr, op);
	tr->ps_opptr = NULL;
}

/* is pr an ancestor of (or) q?  proctree_mtx held */
static int
inferior(struct process *pr, struct process *q)
{
	PROCTREE_ASSERT();
	for (; q != NULL && q->ps_pid != 0; q = q->ps_pptr)
		if (q == pr)
			return 1;
	return 0;
}

/* ---- registers ---- */

int
process_read_regs(struct proc *t, struct reg *r)
{
	struct trapframe *tf = t->p_tf;

	memcpy(r->r_reg, tf->tf_x, sizeof(r->r_reg));
	r->r_lr = tf->tf_lr;
	r->r_sp = tf->tf_sp;
	r->r_pc = tf->tf_elr;
	r->r_spsr = tf->tf_spsr;
	r->r_tpidr = t->p_tcb;
	return 0;
}

int
process_write_regs(struct proc *t, struct reg *r)
{
	struct trapframe *tf = t->p_tf;

	memcpy(tf->tf_x, r->r_reg, sizeof(tf->tf_x));
	tf->tf_lr = r->r_lr;
	tf->tf_sp = r->r_sp;
	tf->tf_elr = r->r_pc;
	/* only the flags (NZCV, ...) are the user's; mode bits stay EL0 */
	tf->tf_spsr = (0xff0f0000 & r->r_spsr) | (tf->tf_spsr & 0x0020ffff);
	cpu_regs_drop(t);
	t->p_tcb = r->r_tpidr;
	return 0;
}

int
process_read_fpregs(struct proc *t, struct fpreg *f)
{
	*f = t->p_pcb.pcb_fp;	/* saved when it was switched out */
	return 0;
}

int
process_write_fpregs(struct proc *t, struct fpreg *f)
{
	cpu_regs_drop(t);
	t->p_pcb.pcb_fp = *f;	/* loaded when it goes to user mode */
	return 0;
}

int
process_sstep(struct proc *t, int on)
{
	if (on)
		t->p_tf->tf_spsr |= PSR_SS;
	else
		t->p_tf->tf_spsr &= ~PSR_SS;
	return 0;
}

int
process_set_pc(struct proc *t, caddr_t addr)
{
	t->p_tf->tf_elr = (uint64_t)addr;
	return 0;
}

/* ---- memory ---- */

int
process_checkioperm(struct proc *p, struct process *tr)
{
	uid_t ruid;

	mtx_enter(&tr->ps_mtx);		/* setuid replaces ps_ucred */
	ruid = tr->ps_ucred->cr_ruid;
	mtx_leave(&tr->ps_mtx);
	if ((ruid != p->p_ucred->cr_ruid ||
	    (tr->ps_flags & PS_SUGID)) && suser(p) != 0)
		return EPERM;
	if (tr->ps_pid == 1 && suser(p) != 0)
		return EPERM;
	return 0;
}

/*
 * One page of the target, for reading or (write != 0) writing.  Writes
 * make the page private to the target first: a frame shared with another
 * process (COW after fork, or read-only text mapped in both) is copied.
 * Returns the kernel (DMAP) address of va's byte, or NULL.
 */
static char *
tr_page(struct vmspace *vm, vaddr_t va, int write)
{
	vaddr_t pva = trunc_page(va);
	struct vm_map_entry *e = uvm_lookup(vm, pva);
	paddr_t pa;
	uint64_t *pte;

	if (e == NULL || (e->e_flags & ME_GUARD))
		return NULL;
	/* a writable shared file: the page everybody has */
	if (write && (e->e_flags & ME_SHFILE) && (e->e_prot & PROT_WRITE)) {
		if (uvm_fault(vm, pva, 1, 0) != 0 ||
		    (pte = pmap_pte(vm->vm_pmap, pva)) == NULL ||
		    !(*pte & 1))
			return NULL;
		return (char *)PHYS_TO_DMAP(*pte & ATTR_ADDR_MASK) +
		    (va - pva);
	}
	pte = pmap_pte(vm->vm_pmap, pva);
	if (pte == NULL || !(*pte & 1)) {
		/* bring it in as the target would on a read */
		if (uvm_fault(vm, pva, 0, (e->e_prot & PROT_EXEC) &&
		    !(e->e_prot & PROT_READ)) != 0)
			return NULL;
		pte = pmap_pte(vm->vm_pmap, pva);
		if (pte == NULL || !(*pte & 1))
			return NULL;
	}
	if (write) {
		/* after the fault, which may have let a fork in */
		pmap_unshare(vm->vm_pmap, pva, 1);
		pte = pmap_pte(vm->vm_pmap, pva);
	}
	pa = *pte & ATTR_ADDR_MASK;
	if (write) {
		struct vm_page *pg = PHYS_TO_VM_PAGE(pa);
		if ((pg && pg->refs > 1) || (*pte & ATTR_SW_COW) ||
		    (*pte & ATTR_SW_FCLEAN) || !(e->e_prot & PROT_WRITE)) {
			paddr_t npa = uvm_page_alloc_pa(0);
			memcpy((void *)PHYS_TO_DMAP(npa),
			    (void *)PHYS_TO_DMAP(pa), PAGE_SIZE);
			/* keep the target's protection (text stays r-x) */
			pmap_enter(vm->vm_pmap, pva, npa, e->e_prot, 0);
			uvm_page_unref(pa);
			pa = npa;
		}
	}
	return (char *)PHYS_TO_DMAP(pa) + (va - pva);
}

/* tr is held (process_hold); its address space gets a reference of ours */
int
process_domem(struct proc *p, struct process *tr, struct uio *uio, int req)
{
	struct vmspace *vm;
	int write = uio->uio_rw == UIO_WRITE, err = 0;

	mtx_enter(&tr->ps_mtx);		/* exit detaches it under ps_mtx */
	vm = (tr->ps_flags & (PS_ZOMBIE | PS_EXITING)) ? NULL : tr->ps_vmspace;
	if (vm != NULL)
		__atomic_add_fetch(&vm->vm_refs, 1, __ATOMIC_RELAXED);
	mtx_leave(&tr->ps_mtx);
	if (vm == NULL)
		return EFAULT;
	char *bounce = malloc(PAGE_SIZE, M_TEMP, M_WAITOK);

	while (uio->uio_resid > 0) {
		vaddr_t va = (vaddr_t)uio->uio_offset;
		size_t n = MIN(uio->uio_resid, PAGE_SIZE - (va & PAGE_MASK));
		char *k;

		if (va >= VM_MAXUSER_ADDRESS) {
			err = EFAULT;
			break;
		}
		/*
		 * Through a bounce buffer: uiomove may fault on the tracer's
		 * own memory, which must not happen under the target's
		 * address-space lock (two processes could wait on each other).
		 */
		if (write && (err = uiomove(bounce, n, uio)) != 0)
			break;
		vm_lock(vm);
		if ((k = tr_page(vm, va, write)) == NULL) {
			vm_unlock(vm);
			err = EFAULT;
			break;
		}
		if (write) {
			memcpy(k, bounce, n);
			/* the target may execute what we wrote (breakpoints) */
			dcache_wb_poc((vaddr_t)k, n);
			__asm volatile("ic ialluis; dsb ish; isb" ::: "memory");
		} else
			memcpy(bounce, k, n);
		vm_unlock(vm);
		if (!write && (err = uiomove(bounce, n, uio)) != 0)
			break;
	}
	free(bounce, M_TEMP, PAGE_SIZE);
	uvmspace_free(vm);
	return err;
}

/* ---- the system call ---- */

static int ptrace_copying(struct proc *, struct process *, int, caddr_t, int,
    register_t *);

int
sys_ptrace(struct proc *p, uint64_t *args, register_t *retval)
{
	int req = (int)args[0], data = (int)args[3];
	pid_t pid = (pid_t)args[1];
	caddr_t addr = (caddr_t)args[2];
	struct process *tr;
	struct proc *t;
	int err = 0;

	if (req == PT_TRACE_ME) {
		struct process *pr = p->p_p;
		PROCTREE_LOCK();
		if (pr->ps_flags & PS_TRACED)
			err = EBUSY;
		else {
			PSFLAG_SET(pr, PS_TRACED);
			pr->ps_opptr = pr->ps_pptr;
			pr->ps_ptsig = 0;
		}
		PROCTREE_UNLOCK();
		return err;
	}

	/*
	 * Lookup, checks, attach, detach and resume under proctree_mtx (none
	 * of them sleeps).  Requests that copy (memory, registers) hold the
	 * tracee instead and drop the lock.
	 */
	PROCTREE_LOCK();
	if ((tr = prfind(pid)) == NULL) {
		PROCTREE_UNLOCK();
		return ESRCH;
	}
	if (tr->ps_flags & (PS_SYSTEM | PS_ZOMBIE | PS_EXITING)) {
		PROCTREE_UNLOCK();
		return (req == PT_ATTACH) ? EPERM : ESRCH;
	}

	if (req == PT_ATTACH) {
		if (tr == p->p_p || inferior(tr, p->p_p))
			err = EINVAL;		/* ourselves or an ancestor */
		else if (tr->ps_flags & PS_TRACED)
			err = EBUSY;
		else if ((err = process_checkioperm(p, tr)) == 0) {
			PSFLAG_SET(tr, PS_TRACED);
			tr->ps_opptr = tr->ps_pptr;
			tr->ps_ptsig = 0;
			process_reparent(tr, p->p_p);
			prsignal(tr, SIGSTOP);
		}
		PROCTREE_UNLOCK();
		return err;
	}

	/* everything else: our tracee, and (but for PT_KILL) stopped */
	if (!(tr->ps_flags & PS_TRACED) || tr->ps_pptr != p->p_p)
		err = ESRCH;
	else if (req != PT_KILL && !(tr->ps_flags & PS_STOPPED))
		err = EBUSY;
	if (err) {
		PROCTREE_UNLOCK();
		return err;
	}

	switch (req) {
	case PT_CONTINUE:
	case PT_STEP:
	case PT_DETACH:
	case PT_KILL:
		if (req == PT_KILL)
			data = SIGKILL;
		else if (data < 0 || data >= NSIG) {
			PROCTREE_UNLOCK();
			return EINVAL;
		}
		mtx_enter(&tr->ps_mtx);
		if ((t = tr_thread(tr, 0)) == NULL) {
			mtx_leave(&tr->ps_mtx);
			PROCTREE_UNLOCK();
			return ESRCH;
		}
		if (req != PT_KILL)
			process_sstep(t, req == PT_STEP);
		/* addr 1: carry on where it stopped */
		if ((req == PT_CONTINUE || req == PT_STEP) &&
		    addr != (caddr_t)1)
			process_set_pc(t, addr);
		mtx_leave(&tr->ps_mtx);
		if (req == PT_DETACH)
			process_untrace(tr);
		if (req == PT_KILL) {
			prsignal(tr, SIGKILL);	/* resumes it too */
			PROCTREE_UNLOCK();
			return 0;
		}
		tr->ps_ptsig = data;
		PSFLAG_CLR(tr, PS_WAITED);
		process_resume(tr);
		PROCTREE_UNLOCK();
		return 0;
	}

	process_hold(tr);
	PROCTREE_UNLOCK();
	err = ptrace_copying(p, tr, req, addr, data, retval);
	process_rele(tr);
	return err;
}

/* the requests that copy data: tr is held, no lock */
static int
ptrace_copying(struct proc *p, struct process *tr, int req, caddr_t addr,
    int data, register_t *retval)
{
	struct proc *t;
	int err;

	switch (req) {
	case PT_READ_I:
	case PT_READ_D:
	case PT_WRITE_I:
	case PT_WRITE_D: {
		int word = data;
		struct iovec iov = { &word, sizeof(word) };
		struct uio uio = { &iov, 1, (off_t)(vaddr_t)addr, sizeof(word),
		    UIO_SYSSPACE, (req == PT_WRITE_I || req == PT_WRITE_D) ?
		    UIO_WRITE : UIO_READ, p };

		if ((err = process_domem(p, tr, &uio, req)) != 0)
			return err;
		if (req == PT_READ_I || req == PT_READ_D)
			retval[0] = word;
		return 0;
	}

	case PT_IO: {
		struct ptrace_io_desc piod;
		struct iovec iov;
		struct uio uio;

		if ((err = copyin(addr, &piod, sizeof(piod))) != 0)
			return err;
		iov.iov_base = piod.piod_addr;
		iov.iov_len = piod.piod_len;
		uio.uio_iov = &iov;
		uio.uio_iovcnt = 1;
		uio.uio_offset = (off_t)(vaddr_t)piod.piod_offs;
		uio.uio_resid = piod.piod_len;
		uio.uio_segflg = UIO_USERSPACE;
		uio.uio_procp = p;
		switch (piod.piod_op) {
		case PIOD_READ_D:
		case PIOD_READ_I:
			uio.uio_rw = UIO_READ;
			break;
		case PIOD_WRITE_D:
		case PIOD_WRITE_I:
			uio.uio_rw = UIO_WRITE;
			break;
		default:
			return EINVAL;	/* PIOD_READ_AUXV: not kept */
		}
		err = process_domem(p, tr, &uio, req);
		piod.piod_len -= uio.uio_resid;
		(void)copyout(&piod, addr, sizeof(piod));
		return err;
	}

	/* a thread is only looked at under ps_mtx: it may exit (SIGKILL) */
	case PT_GETREGS:
	case PT_SETREGS: {
		struct reg r;
		if (req == PT_SETREGS &&
		    (err = copyin(addr, &r, sizeof(r))) != 0)
			return err;
		mtx_enter(&tr->ps_mtx);
		if ((t = tr_thread(tr, data)) == NULL)
			err = ESRCH;
		else if (req == PT_GETREGS)
			process_read_regs(t, &r);
		else
			err = process_write_regs(t, &r);
		mtx_leave(&tr->ps_mtx);
		if (err == 0 && req == PT_GETREGS)
			err = copyout(&r, addr, sizeof(r));
		return err;
	}

	case PT_GETFPREGS:
	case PT_SETFPREGS: {
		struct fpreg f;
		if (req == PT_SETFPREGS &&
		    (err = copyin(addr, &f, sizeof(f))) != 0)
			return err;
		mtx_enter(&tr->ps_mtx);
		if ((t = tr_thread(tr, data)) == NULL)
			err = ESRCH;
		else if (req == PT_GETFPREGS)
			process_read_fpregs(t, &f);
		else
			err = process_write_fpregs(t, &f);
		mtx_leave(&tr->ps_mtx);
		if (err == 0 && req == PT_GETFPREGS)
			err = copyout(&f, addr, sizeof(f));
		return err;
	}

	case PT_GET_THREAD_FIRST:
	case PT_GET_THREAD_NEXT: {
		struct ptrace_thread_state pts;

		if (data != sizeof(pts))
			return EINVAL;
		if ((err = copyin(addr, &pts, sizeof(pts))) != 0)
			return err;
		mtx_enter(&tr->ps_mtx);
		t = TAILQ_FIRST(&tr->ps_threads);
		if (req == PT_GET_THREAD_NEXT) {
			if ((t = tr_thread(tr, pts.pts_tid)) == NULL) {
				mtx_leave(&tr->ps_mtx);
				return ESRCH;
			}
			t = TAILQ_NEXT(t, p_thr_link);
		}
		memset(&pts, 0, sizeof(pts));
		pts.pts_tid = t ? t->p_tid : -1;
		if (t)
			strlcpy(pts.pts_name, t->p_name, sizeof(pts.pts_name));
		mtx_leave(&tr->ps_mtx);
		return copyout(&pts, addr, sizeof(pts));
	}

	case PT_GET_PROCESS_STATE: {
		ptrace_state_t ps;

		if (data != sizeof(ps))
			return EINVAL;
		memset(&ps, 0, sizeof(ps));
		mtx_enter(&tr->ps_mtx);
		t = tr_thread(tr, 0);
		ps.pe_tid = t ? t->p_tid : 0;
		mtx_leave(&tr->ps_mtx);
		return copyout(&ps, addr, sizeof(ps));
	}

	case PT_GET_EVENT_MASK:
	case PT_SET_EVENT_MASK:
		/* no PTRACE_FORK reporting yet: the mask reads as empty */
		if (data != sizeof(ptrace_event_t))
			return EINVAL;
		if (req == PT_GET_EVENT_MASK) {
			ptrace_event_t pe = { 0 };
			return copyout(&pe, addr, sizeof(pe));
		}
		return 0;
	}
	return EINVAL;
}

/*
 * kbind(2): ld.so writes resolved PLT/GOT entries into its own process,
 * through pages that are read-only by then (RELRO).  The first call fixes
 * the caller's PC and a cookie; any later call from elsewhere, or with
 * another cookie, kills the process with SIGILL (OpenBSD's rules).  A
 * NULL param disables kbind for the process (lazy binding off).
 */

int
sys_kbind(struct proc *p, uint64_t *args, register_t *retval)
{
	const struct __kbind *up = (const struct __kbind *)args[0];
	size_t psize = (size_t)args[1];
	uint64_t cookie = args[2];
	struct process *pr = p->p_p;
	union {
		struct __kbind uk[KBIND_BLOCK_MAX];
		char upad[KBIND_BLOCK_MAX * sizeof(struct __kbind) +
		    KBIND_DATA_MAX];
	} param;
	u_long pc = p->p_tf->tf_elr;
	const char *data;
	size_t s;
	int count, err = 0, sigill = 0;

	if (up == NULL) {
		if (pr->ps_kbind_addr == 0)
			pr->ps_kbind_addr = BOGO_PC;
		else if (pr->ps_kbind_addr != BOGO_PC)
			sigill = 1;
	} else if (pr->ps_kbind_addr == 0) {
		pr->ps_kbind_addr = pc;
		pr->ps_kbind_cookie = cookie;
	} else if (pc != pr->ps_kbind_addr || pc == BOGO_PC ||
	    pr->ps_kbind_cookie != cookie)
		sigill = 1;
	if (sigill) {
		sigexit(p, SIGILL);
		/* NOTREACHED */
	}
	if (up == NULL)
		return 0;
	if (psize < sizeof(struct __kbind) || psize > sizeof(param))
		return EINVAL;
	if ((err = copyin(up, &param, psize)) != 0)
		return err;
	s = psize;
	for (count = 0; s > 0 && count < KBIND_BLOCK_MAX; count++) {
		if (s < sizeof(struct __kbind))
			return EINVAL;
		s -= sizeof(struct __kbind);
		vaddr_t base = (vaddr_t)param.uk[count].kb_addr;
		size_t n = param.uk[count].kb_size;
		if (base == 0 || n == 0 || n > KBIND_DATA_MAX ||
		    base >= VM_MAXUSER_ADDRESS ||
		    base + n - 1 >= VM_MAXUSER_ADDRESS || s < n)
			return EINVAL;
		s -= n;
	}
	if (s > 0)
		return EINVAL;
	data = (const char *)&param.uk[count];
	for (int i = 0; i < count && err == 0; i++) {
		struct iovec iov = { (void *)data, param.uk[i].kb_size };
		struct uio uio = { &iov, 1,
		    (off_t)(vaddr_t)param.uk[i].kb_addr, param.uk[i].kb_size,
		    UIO_SYSSPACE, UIO_WRITE, p };
		err = process_domem(p, pr, &uio, PT_WRITE_D);
		data += param.uk[i].kb_size;
	}
	return err;
}
