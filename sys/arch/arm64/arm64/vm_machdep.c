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

/*
 * The user's registers that the kernel itself never touches: floating point
 * and the thread pointer.  They stay in the CPU over a system call, and even
 * while other threads run in the kernel.
 *
 * ci_loadregs: p_pcb and p_tcb of curproc are the real ones, to be loaded
 * before it goes to user mode.  Without it the CPU's are.
 * ci_regproc, p_regcpu: when a thread and a CPU name each other, the CPU
 * still has what the thread saved, and it needn't be loaded again.
 *
 * A thread saves them before it goes to sleep, outside sched_lock, and
 * userret() loads them.
 */
static void
regs_save(struct cpu_info *ci, struct proc *p)
{
	fpu_save(&p->p_pcb.pcb_fp);
	/*
	 * User code may set its thread pointer itself (Linux libcs do "msr
	 * tpidr_el0" directly; OpenBSD's goes through __set_tcb).
	 */
	p->p_tcb = READ_SPECIALREG(tpidr_el0);
	ci->ci_loadregs = 1;
}

/* p_pcb.pcb_fp and p_tcb of curproc are up to date after this. */
void
cpu_regs_save(void)
{
	uint64_t s = intr_disable();
	struct cpu_info *ci = curcpu();

	if (!ci->ci_loadregs)
		regs_save(ci, ci->ci_curproc);
	intr_restore(s);
}

/*
 * p_pcb.pcb_fp or p_tcb of p, which is curproc or stopped, is about to
 * change: what a CPU has of them is void, saved or not.
 */
void
cpu_regs_drop(struct proc *p)
{
	uint64_t s = intr_disable();

	if (p == curproc)
		curcpu()->ci_loadregs = 1;
	p->p_regcpu = -1;
	intr_restore(s);
}

/* On the way to user mode, with interrupts off. */
void
cpu_regs_load(void)
{
	struct cpu_info *ci = curcpu();
	struct proc *p = ci->ci_curproc;

	if (ci->ci_regproc != p || p->p_regcpu != ci->ci_cpuid) {
		fpu_load(&p->p_pcb.pcb_fp);
		WRITE_SPECIALREG(tpidr_el0, p->p_tcb);
		ci->ci_regproc = p;
		p->p_regcpu = ci->ci_cpuid;
	}
	ci->ci_loadregs = 0;
}

/* Called with sched_lock held; the new thread releases it. */
void
cpu_switchto(struct proc *old, struct proc *new)
{
	struct cpu_info *ci = curcpu();

	if (old && !ci->ci_loadregs)
		regs_save(ci, old);
	set_curproc(ci, new);
	new->p_stat = SONPROC;
	new->p_cpu = ci->ci_cpuid;
	if (!(new->p_flag & P_SYSTEM)) {
		if (new->p_vmspace)
			pmap_activate(new->p_vmspace->vm_pmap);
		else
			pmap_deactivate();	/* exiting, space gone */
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
	child->p_regcpu = -1;
	if (parent && parent->p_tf && !(parent->p_flag & P_SYSTEM)) {
		*tf = *parent->p_tf;
		if (parent == curproc)
			cpu_regs_save();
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

	memset(tf, 0, sizeof(*tf));
	cpu_regs_drop(p);
	memset(&p->p_pcb.pcb_fp, 0, sizeof(p->p_pcb.pcb_fp));
	tf->tf_sp = sp;
	tf->tf_lr = entry;
	tf->tf_elr = entry;
	tf->tf_spsr = PSR_M_EL0t;
	p->p_tcb = 0;
}

/* The current thread is done with user space (exit). */
void
cpu_user_detach(void)
{
	pmap_deactivate();
}
