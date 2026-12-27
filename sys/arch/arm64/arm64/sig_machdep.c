/* Signal frames: build on the user stack, tear down in sigreturn. */
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/signal.h>
#include <machine/cpu.h>
#include <machine/pcb.h>
#include <uvm/uvm_extern.h>

void	fpu_save(struct fpreg *);
void	fpu_load(struct fpreg *);

/* Layout matches OpenBSD's struct sigframe, plus our FP save area. */
struct sigframe {
	int			sf_signum;
	struct sigcontext	sf_sc;
	siginfo_t		sf_si;
	struct fpreg		sf_fp __aligned(16);
};

#define SF_SC_OFF	offsetof(struct sigframe, sf_sc)

void
sendsig(struct proc *p, int sig, sigset_t mask, siginfo_t *si)
{
	struct trapframe *tf = p->p_tf;
	struct sigacts *ps = p->p_p->ps_sigacts;
	struct sigframe *fp, frame;
	vaddr_t sp = tf->tf_sp;

	if ((ps->ps_sigonstack & sigmask(sig)) &&
	    !(p->p_sigstk.ss_flags & (SS_DISABLE | SS_ONSTACK))) {
		sp = (vaddr_t)p->p_sigstk.ss_sp + p->p_sigstk.ss_size;
		p->p_sigstk.ss_flags |= SS_ONSTACK;
	}
	sp -= sizeof(struct sigframe);
	sp &= ~15UL;
	fp = (struct sigframe *)sp;

	memset(&frame, 0, sizeof(frame));
	frame.sf_signum = sig;
	for (int i = 0; i < 30; i++)
		frame.sf_sc.sc_x[i] = tf->tf_x[i];
	frame.sf_sc.sc_sp = tf->tf_sp;
	frame.sf_sc.sc_lr = tf->tf_lr;
	frame.sf_sc.sc_elr = tf->tf_elr;
	frame.sf_sc.sc_spsr = tf->tf_spsr;
	frame.sf_sc.sc_mask = mask;
	frame.sf_sc.sc_cookie = (long)&fp->sf_sc ^ 0x5157656c636f6d65L;
	if (si)
		frame.sf_si = *si;
	fpu_save(&p->p_pcb.pcb_fp);
	frame.sf_fp = p->p_pcb.pcb_fp;

	if (copyout(&frame, fp, sizeof(frame)) != 0) {
		/* no room for the frame: the process dies */
		sigexit(p, SIGILL);
	}
	tf->tf_x[0] = sig;
	tf->tf_x[1] = si ? (register_t)&fp->sf_si : 0;
	tf->tf_x[2] = (register_t)&fp->sf_sc;
	tf->tf_lr = (register_t)ps->ps_sigact[sig].sa_handler;
	tf->tf_sp = (register_t)fp;
	tf->tf_elr = p->p_p->ps_sigcode;
}

int
sys_sigreturn(struct proc *p, uint64_t *args, register_t *retval)
{
	struct sigcontext *scp = (void *)args[0], ksc;
	struct sigframe *fp = (void *)((char *)scp - SF_SC_OFF);
	struct trapframe *tf = p->p_tf;
	struct fpreg fpr;
	uint64_t s;
	int err;

	if ((err = copyin(scp, &ksc, sizeof(ksc))) != 0)
		return err;
	if (ksc.sc_cookie != ((long)scp ^ 0x5157656c636f6d65L)) {
		psignal(p, SIGSEGV);
		return EFAULT;
	}
	if ((ksc.sc_spsr & PSR_M_MASK) != PSR_M_EL0t ||
	    (ksc.sc_spsr & (PSR_I | PSR_F | PSR_A | PSR_D)) != 0)
		return EINVAL;
	if ((err = copyin(&fp->sf_fp, &fpr, sizeof(fpr))) != 0)
		return err;
	for (int i = 0; i < 30; i++)
		tf->tf_x[i] = ksc.sc_x[i];
	tf->tf_sp = ksc.sc_sp;
	tf->tf_lr = ksc.sc_lr;
	tf->tf_elr = ksc.sc_elr;
	tf->tf_spsr = ksc.sc_spsr;
	s = intr_disable();	/* a switch in between would save the old ones */
	p->p_pcb.pcb_fp = fpr;
	fpu_load(&p->p_pcb.pcb_fp);
	intr_restore(s);
	p->p_sigmask = ksc.sc_mask & ~(sigmask(SIGKILL) | sigmask(SIGSTOP));
	if (p->p_sigstk.ss_flags & SS_ONSTACK) {
		vaddr_t lo = (vaddr_t)p->p_sigstk.ss_sp;
		if (ksc.sc_sp < lo || ksc.sc_sp >= lo + p->p_sigstk.ss_size)
			p->p_sigstk.ss_flags &= ~SS_ONSTACK;
	}
	return EJUSTRETURN;
}
_Static_assert(SF_SC_OFF == 8, "sigcode assumes sf_sc at +8");
