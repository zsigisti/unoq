/* Machine-dependent process support: switching, fork, exec registers. */
#include <sys/systm.h>
#include <sys/proc.h>
#include <machine/cpu.h>
#include <machine/pmap.h>
#include <machine/cpufunc.h>
#include <uvm/uvm_extern.h>

void	switch_stack(uint64_t *oldsp, uint64_t newsp);
void	fpu_save(struct fpreg *);
void	fpu_load(struct fpreg *);

#define KSTACK_ORDER	2		/* 16 KiB */
#define KSTACK_SIZE	(PAGE_SIZE << KSTACK_ORDER)

/* Called with sched_lock held; the new thread releases it. */
void
cpu_switchto(struct proc *old, struct proc *new)
{
	struct cpu_info *ci = curcpu();

	if (old && !(old->p_flag & P_SYSTEM)) {
		fpu_save(&old->p_pcb.pcb_fp);
		/*
		 * User code may set its thread pointer itself (Linux libcs
		 * do "msr tpidr_el0" directly; OpenBSD's goes through
		 * __set_tcb): keep the live value, or the next switch back
		 * would restore a stale one and lose the thread's TLS.
		 */
		old->p_tcb = READ_SPECIALREG(tpidr_el0);
	}
	set_curproc(ci, new);
	new->p_stat = SONPROC;
	new->p_cpu = ci->ci_cpuid;
	if (!(new->p_flag & P_SYSTEM)) {
		if (new->p_vmspace)
			pmap_activate(new->p_vmspace->vm_pmap);
		else
			pmap_deactivate();	/* exiting, space gone */
		fpu_load(&new->p_pcb.pcb_fp);
		WRITE_SPECIALREG(tpidr_el0, new->p_tcb);
	} else
		pmap_deactivate();
	if (old)
		switch_stack(&old->p_pcb.pcb_sp, new->p_pcb.pcb_sp);
	else {
		uint64_t dummy;
		switch_stack(&dummy, new->p_pcb.pcb_sp);
	}
}

vaddr_t
kstack_alloc(void)
{
	paddr_t pa = uvm_pages_alloc(KSTACK_ORDER, 0);
	if (pa == 0)
		return 0;
	return PHYS_TO_DMAP(pa);
}

void
kstack_free(vaddr_t va)
{
	uvm_pages_free(DMAP_TO_PHYS(va), KSTACK_ORDER);
}

/*
 * Set up child's kernel stack: trapframe at the top (a copy of the
 * parent's, if any) and below it a switch frame that enters
 * proc_trampoline -> func(arg).  For a user child, func returns and the
 * trampoline falls into exception_return with SP at the trapframe.
 */
void
cpu_fork(struct proc *parent, struct proc *child, void (*func)(void *),
    void *arg)
{
	vaddr_t top = child->p_kstack + KSTACK_SIZE;
	struct trapframe *tf = (struct trapframe *)(top - sizeof(*tf));
	uint64_t *sf;

	child->p_tf = tf;
	if (parent && parent->p_tf && !(parent->p_flag & P_SYSTEM)) {
		*tf = *parent->p_tf;
		if (parent == curproc)
			fpu_save(&parent->p_pcb.pcb_fp);
		child->p_pcb.pcb_fp = parent->p_pcb.pcb_fp;
	} else
		memset(tf, 0, sizeof(*tf));

	sf = (uint64_t *)tf - 12;
	memset(sf, 0, 12 * 8);
	sf[0] = (uint64_t)func;			/* x19 */
	sf[1] = (uint64_t)arg;			/* x20 */
	sf[11] = (uint64_t)proc_trampoline;	/* x30 */
	child->p_pcb.pcb_sp = (uint64_t)sf;
}

void
cpu_exec_setregs(struct proc *p, vaddr_t entry, vaddr_t sp)
{
	struct trapframe *tf = p->p_tf;
	uint64_t s;

	memset(tf, 0, sizeof(*tf));
	s = intr_disable();	/* a switch in between would save the old ones */
	memset(&p->p_pcb.pcb_fp, 0, sizeof(p->p_pcb.pcb_fp));
	if (p == curproc)
		fpu_load(&p->p_pcb.pcb_fp);
	tf->tf_sp = sp;
	tf->tf_lr = entry;
	tf->tf_elr = entry;
	tf->tf_spsr = PSR_M_EL0t;
	p->p_tcb = 0;
	WRITE_SPECIALREG(tpidr_el0, 0);
	intr_restore(s);
}

/* The current thread is done with user space (exit). */
void
cpu_user_detach(void)
{
	pmap_deactivate();
}
