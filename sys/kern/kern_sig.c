/*
 * Signals, after 4.4BSD: psignal() posts, issignal() decides at a safe
 * point (userret or an interruptible sleep), postsig() delivers.
 */
#include <sys/systm.h>
#include <sys/malloc.h>
#include <sys/proc.h>
#include <sys/signal.h>
#include <sys/wait.h>
#include <sys/lock.h>
#include <sys/tty.h>
#include <machine/cpu.h>
#include <uvm/uvm_extern.h>

#define SA_KILL		0x01
#define SA_CORE		0x02
#define SA_STOP		0x04
#define SA_TTYSTOP	0x08
#define SA_IGNORE	0x10
#define SA_CONT		0x20
#define SA_CANTMASK	0x40

static const int sigprop[NSIG] = {
	[SIGHUP] = SA_KILL,		[SIGINT] = SA_KILL,
	[SIGQUIT] = SA_KILL | SA_CORE,	[SIGILL] = SA_KILL | SA_CORE,
	[SIGTRAP] = SA_KILL | SA_CORE,	[SIGABRT] = SA_KILL | SA_CORE,
	[SIGEMT] = SA_KILL | SA_CORE,	[SIGFPE] = SA_KILL | SA_CORE,
	[SIGKILL] = SA_KILL | SA_CANTMASK,
	[SIGBUS] = SA_KILL | SA_CORE,	[SIGSEGV] = SA_KILL | SA_CORE,
	[SIGSYS] = SA_KILL | SA_CORE,	[SIGPIPE] = SA_KILL,
	[SIGALRM] = SA_KILL,		[SIGTERM] = SA_KILL,
	[SIGURG] = SA_IGNORE,
	[SIGSTOP] = SA_STOP | SA_CANTMASK,
	[SIGTSTP] = SA_STOP | SA_TTYSTOP, [SIGCONT] = SA_IGNORE | SA_CONT,
	[SIGCHLD] = SA_IGNORE,		[SIGTTIN] = SA_STOP | SA_TTYSTOP,
	[SIGTTOU] = SA_STOP | SA_TTYSTOP, [SIGIO] = SA_IGNORE,
	[SIGXCPU] = SA_KILL,		[SIGXFSZ] = SA_KILL,
	[SIGVTALRM] = SA_KILL,		[SIGPROF] = SA_KILL,
	[SIGWINCH] = SA_IGNORE,		[SIGINFO] = SA_IGNORE,
	[SIGUSR1] = SA_KILL,		[SIGUSR2] = SA_KILL,
	[SIGTHR] = SA_IGNORE,
};

#define CANTMASK	(sigmask(SIGKILL) | sigmask(SIGSTOP))
#define STOPSIGMASK	(sigmask(SIGSTOP) | sigmask(SIGTSTP) | \
			 sigmask(SIGTTIN) | sigmask(SIGTTOU))

void
siginit(struct proc *p)
{
	struct sigacts *ps = p->p_sigacts;

	memset(ps, 0, sizeof(*ps));
	for (int i = 1; i < NSIG; i++)
		if (sigprop[i] & SA_IGNORE && i != SIGCONT)
			ps->ps_sigignore |= sigmask(i);
}

/* exec: caught signals revert to default; ignored stay ignored. */
void
execsigs(struct proc *p)
{
	struct sigacts *ps = p->p_sigacts;

	for (int i = 1; i < NSIG; i++) {
		if (ps->ps_sigcatch & sigmask(i)) {
			ps->ps_sigcatch &= ~sigmask(i);
			if (sigprop[i] & SA_IGNORE) {
				if (i != SIGCONT)
					ps->ps_sigignore |= sigmask(i);
				p->p_siglist &= ~sigmask(i);
			}
			ps->ps_sigact[i].sa_handler = SIG_DFL;
		}
		ps->ps_sigact[i].sa_flags = 0;
		ps->ps_sigact[i].sa_mask = 0;
	}
	ps->ps_sigonstack = ps->ps_siginfo = ps->ps_sigreset =
	    ps->ps_signodefer = 0;
	ps->ps_flags &= ~SAS_NOCLDWAIT;
	if (ps->ps_sigact[SIGCHLD].sa_handler == SIG_IGN)
		ps->ps_sigact[SIGCHLD].sa_handler = SIG_DFL;
	p->p_sigstk.ss_flags = SS_DISABLE;
	p->p_sigstk.ss_size = 0;
	p->p_sigstk.ss_sp = NULL;
}

void
psignal_info(struct proc *p, int sig, siginfo_t *si)
{
	int prop;
	sigset_t mask;

	if (sig <= 0 || sig >= NSIG)
		return;
	if (p->p_stat == SZOMB || p->p_stat == SDEAD ||
	    (p->p_flag & P_SYSTEM))
		return;
	prop = sigprop[sig];
	mask = sigmask(sig);

	if (prop & SA_CONT)
		p->p_siglist &= ~STOPSIGMASK;
	if (prop & SA_STOP) {
		p->p_siglist &= ~sigmask(SIGCONT);
		/* tty stops to an orphaned group are discarded */
		if ((prop & SA_TTYSTOP) && p->p_pgrp &&
		    p->p_pgrp->pg_jobc == 0 &&
		    p->p_sigacts->ps_sigact[sig].sa_handler == SIG_DFL)
			return;
	}

	if ((p->p_sigacts->ps_sigignore & mask) && !(prop & SA_CONT))
		return;
	if (!(p->p_sigacts->ps_sigignore & mask)) {
		p->p_siglist |= mask;
		if (si)
			p->p_si[sig] = *si;
		else {
			memset(&p->p_si[sig], 0, sizeof(siginfo_t));
			p->p_si[sig].si_signo = sig;
			p->p_si[sig].si_code = SI_USER;
		}
	}

	switch (p->p_stat) {
	case SSTOP:
		if (sig == SIGKILL) {
			setrunnable(p);
		} else if (prop & SA_CONT) {
			p->p_flag |= P_CONTINUED;
			wakeup(p->p_pptr);
			if (p->p_sigacts->ps_sigact[sig].sa_handler == SIG_DFL)
				p->p_siglist &= ~mask;
			setrunnable(p);
		}
		break;
	case SSLEEP:
		if ((p->p_flag & P_SINTR) &&
		    ((p->p_siglist & ~p->p_sigmask) || sig == SIGKILL)) {
			spin_lock(&sched_lock);
			unsleep(p);
			spin_unlock(&sched_lock);
		}
		break;
	case SONPROC:
		/* running on another CPU: it checks at userret */
		break;
	default:
		break;
	}
}

void
psignal(struct proc *p, int sig)
{
	psignal_info(p, sig, NULL);
}

static void
proc_stop(struct proc *p, int sig)
{
	int depth;

	p->p_xstat = sig;
	p->p_flag &= ~P_WAITED;
	if (!(p->p_pptr->p_sigacts->ps_flags & SAS_NOCLDSTOP))
		psignal(p->p_pptr, SIGCHLD);
	wakeup(p->p_pptr);
	/* stopped before the giant lock goes, as in tsleep: no lost SIGCONT */
	spin_lock(&sched_lock);
	p->p_stat = SSTOP;
	depth = kernel_lock_release_all();
	mi_switch();
	spin_unlock(&sched_lock);
	kernel_lock_reacquire(depth);
}

/*
 * Return the next signal to act on, or 0.  Default-stop and default-
 * ignore signals are handled here.
 */
int
cursig(struct proc *p)
{
	for (;;) {
		sigset_t pend = p->p_siglist & ~p->p_sigmask;
		int sig, prop;

		if (p->p_flag & P_PPWAIT)
			pend &= ~STOPSIGMASK;
		if (pend == 0)
			return 0;
		sig = __builtin_ffs(pend);
		prop = sigprop[sig];

		if (p->p_sigacts->ps_sigignore & sigmask(sig)) {
			p->p_siglist &= ~sigmask(sig);
			continue;
		}
		if (p->p_sigacts->ps_sigact[sig].sa_handler == SIG_DFL) {
			if (p->p_pid <= 1 && sig != SIGKILL) {
				p->p_siglist &= ~sigmask(sig);	/* init */
				continue;
			}
			if (prop & SA_STOP) {
				p->p_siglist &= ~sigmask(sig);
				if ((prop & SA_TTYSTOP) && p->p_pgrp &&
				    p->p_pgrp->pg_jobc == 0)
					continue;
				proc_stop(p, sig);
				continue;
			}
			if (prop & SA_IGNORE) {
				p->p_siglist &= ~sigmask(sig);
				continue;
			}
		}
		return sig;
	}
}

int
issignal(struct proc *p)
{
	return cursig(p);
}

void
postsig(struct proc *p, int sig)
{
	struct sigacts *ps = p->p_sigacts;
	struct sigaction *sa = &ps->ps_sigact[sig];
	siginfo_t si = p->p_si[sig];
	sigset_t returnmask;

	p->p_siglist &= ~sigmask(sig);
	if (sa->sa_handler == SIG_DFL)
		sigexit(p, sig);
	if (p->p_flag & P_SIGSUSPEND) {
		returnmask = p->p_oldmask;
		p->p_flag &= ~P_SIGSUSPEND;
	} else
		returnmask = p->p_sigmask;
	sendsig(p, sig, returnmask, (ps->ps_siginfo & sigmask(sig)) ? &si :
	    NULL);
	p->p_sigmask |= sa->sa_mask & ~CANTMASK;
	if (!(ps->ps_signodefer & sigmask(sig)))
		p->p_sigmask |= sigmask(sig);
	if (ps->ps_sigreset & sigmask(sig)) {
		sa->sa_handler = SIG_DFL;
		ps->ps_sigcatch &= ~sigmask(sig);
		if (sig != SIGCONT && (sigprop[sig] & SA_IGNORE))
			ps->ps_sigignore |= sigmask(sig);
	}
}

void
sigexit(struct proc *p, int sig)
{
	int core = (sigprop[sig] & SA_CORE) ? WCOREFLAG : 0;

	if (sig == SIGSEGV || sig == SIGBUS || sig == SIGILL)
		printf("pid %d (%s): signal %d\n", p->p_pid, p->p_comm, sig);
	(void)core;	/* no core dumps (yet) */
	exit1(p, W_EXITCODE(0, sig));
}

/* Synchronous fault in user mode. */
void
trapsignal_fault(struct trapframe *tf, int sig, int code)
{
	struct proc *p = curproc;
	siginfo_t si;

	memset(&si, 0, sizeof(si));
	si.si_signo = sig;
	si.si_code = code;
	si.si_addr = (void *)tf->tf_far;
	KERNEL_LOCK();
	if ((p->p_sigmask & sigmask(sig)) ||
	    (p->p_sigacts->ps_sigignore & sigmask(sig)) ||
	    p->p_sigacts->ps_sigact[sig].sa_handler == SIG_DFL) {
		/* cannot be handled: unblock and kill */
		p->p_sigmask &= ~sigmask(sig);
		p->p_sigacts->ps_sigignore &= ~sigmask(sig);
		p->p_sigacts->ps_sigact[sig].sa_handler = SIG_DFL;
	}
	psignal_info(p, sig, &si);
	KERNEL_UNLOCK();
}

/* Return to user mode: deliver signals, honour reschedule requests. */
void
userret(struct trapframe *tf)
{
	struct proc *p = curproc;
	int sig;

	(void)tf;
	if (curcpu()->ci_want_resched)
		yield();
	if (p->p_siglist & ~p->p_sigmask) {
		KERNEL_LOCK();
		while ((sig = cursig(p)) != 0)
			postsig(p, sig);
		KERNEL_UNLOCK();
	}
}

/* ---------------- syscalls ---------------- */

int
sys_sigaction(struct proc *p, uint64_t *args, register_t *retval)
{
	int sig = (int)args[0];
	const struct sigaction *nsa = (const void *)args[1];
	struct sigaction *osa = (void *)args[2];
	struct sigacts *ps = p->p_sigacts;
	struct sigaction sa;
	sigset_t bit;
	int err;

	if (sig <= 0 || sig >= NSIG)
		return EINVAL;
	bit = sigmask(sig);
	if (osa) {
		sa = ps->ps_sigact[sig];
		sa.sa_flags = 0;
		if (ps->ps_sigonstack & bit)
			sa.sa_flags |= SA_ONSTACK;
		if (ps->ps_siginfo & bit)
			sa.sa_flags |= SA_SIGINFO;
		if (ps->ps_sigreset & bit)
			sa.sa_flags |= SA_RESETHAND;
		if (ps->ps_signodefer & bit)
			sa.sa_flags |= SA_NODEFER;
		sa.sa_flags |= ps->ps_sigact[sig].sa_flags & SA_RESTART;
		if (sig == SIGCHLD) {
			if (ps->ps_flags & SAS_NOCLDSTOP)
				sa.sa_flags |= SA_NOCLDSTOP;
			if (ps->ps_flags & SAS_NOCLDWAIT)
				sa.sa_flags |= SA_NOCLDWAIT;
		}
		if ((err = copyout(&sa, osa, sizeof(sa))))
			return err;
	}
	if (nsa == NULL)
		return 0;
	if ((err = copyin(nsa, &sa, sizeof(sa))))
		return err;
	if ((sig == SIGKILL || sig == SIGSTOP) && sa.sa_handler != SIG_DFL)
		return EINVAL;

	ps->ps_sigact[sig].sa_handler = sa.sa_handler;
	ps->ps_sigact[sig].sa_mask = sa.sa_mask & ~CANTMASK;
	ps->ps_sigact[sig].sa_flags = sa.sa_flags;
#define FLAGBIT(f, set) do { if (sa.sa_flags & (f)) set |= bit; \
	else set &= ~bit; } while (0)
	FLAGBIT(SA_ONSTACK, ps->ps_sigonstack);
	FLAGBIT(SA_SIGINFO, ps->ps_siginfo);
	FLAGBIT(SA_RESETHAND, ps->ps_sigreset);
	FLAGBIT(SA_NODEFER, ps->ps_signodefer);
	if (sig == SIGCHLD) {
		if (sa.sa_flags & SA_NOCLDSTOP)
			ps->ps_flags |= SAS_NOCLDSTOP;
		else
			ps->ps_flags &= ~SAS_NOCLDSTOP;
		if ((sa.sa_flags & SA_NOCLDWAIT) || sa.sa_handler == SIG_IGN)
			ps->ps_flags |= SAS_NOCLDWAIT;
		else
			ps->ps_flags &= ~SAS_NOCLDWAIT;
	}
	if (sa.sa_handler == SIG_IGN ||
	    (sa.sa_handler == SIG_DFL && (sigprop[sig] & SA_IGNORE))) {
		p->p_siglist &= ~bit;
		if (sig != SIGCONT || sa.sa_handler == SIG_IGN)
			ps->ps_sigignore |= bit;
		ps->ps_sigcatch &= ~bit;
	} else {
		ps->ps_sigignore &= ~bit;
		if (sa.sa_handler == SIG_DFL)
			ps->ps_sigcatch &= ~bit;
		else
			ps->ps_sigcatch |= bit;
	}
	return 0;
}

int
sys_sigprocmask(struct proc *p, uint64_t *args, register_t *retval)
{
	int how = (int)args[0];
	sigset_t mask = (sigset_t)args[1] & ~CANTMASK;

	retval[0] = p->p_sigmask;
	switch (how) {
	case SIG_BLOCK:
		p->p_sigmask |= mask;
		break;
	case SIG_UNBLOCK:
		p->p_sigmask &= ~mask;
		break;
	case SIG_SETMASK:
		p->p_sigmask = mask;
		break;
	default:
		return EINVAL;
	}
	return 0;
}

int
sys_sigpending(struct proc *p, uint64_t *args, register_t *retval)
{
	retval[0] = p->p_siglist;
	return 0;
}

int
sys_sigsuspend(struct proc *p, uint64_t *args, register_t *retval)
{
	p->p_oldmask = p->p_sigmask;
	p->p_flag |= P_SIGSUSPEND;
	p->p_sigmask = (sigset_t)args[0] & ~CANTMASK;
	while (tsleep(&p->p_sigacts, PCATCH, "pause", 0) == 0)
		;
	/* postsig restores p_oldmask through the signal frame */
	return EINTR;
}

int
sys_sigaltstack(struct proc *p, uint64_t *args, register_t *retval)
{
	const stack_t *nss = (const void *)args[0];
	stack_t *oss = (void *)args[1], ss;
	int err;

	if (oss && (err = copyout(&p->p_sigstk, oss, sizeof(*oss))))
		return err;
	if (nss == NULL)
		return 0;
	if ((err = copyin(nss, &ss, sizeof(ss))))
		return err;
	if (p->p_sigstk.ss_flags & SS_ONSTACK)
		return EPERM;
	if (ss.ss_flags & ~SS_DISABLE)
		return EINVAL;
	if (!(ss.ss_flags & SS_DISABLE) && ss.ss_size < MINSIGSTKSZ)
		return ENOMEM;
	p->p_sigstk = ss;
	return 0;
}

static int
cansignal(struct proc *p, struct proc *q, int sig)
{
	struct ucred *a = p->p_ucred, *b = q->p_ucred;

	if (a->cr_uid == 0)
		return 1;
	if (a->cr_ruid == b->cr_ruid || a->cr_uid == b->cr_ruid ||
	    a->cr_ruid == b->cr_svuid || a->cr_uid == b->cr_svuid)
		return 1;
	if (sig == SIGCONT && p->p_pgrp && q->p_pgrp &&
	    p->p_pgrp->pg_session == q->p_pgrp->pg_session)
		return 1;
	return 0;
}

static int
killpg1(struct proc *cp, int sig, int pgid, int all)
{
	struct proc *p;
	int nfound = 0;

	if (all) {
		LIST_FOREACH(p, &allproc, p_list) {
			if (p->p_pid <= 1 || (p->p_flag & P_SYSTEM) ||
			    p == cp || !cansignal(cp, p, sig))
				continue;
			nfound++;
			if (sig)
				psignal(p, sig);
		}
	} else {
		struct pgrp *pg = pgid == 0 ? cp->p_pgrp : pgfind(pgid);
		if (pg == NULL)
			return ESRCH;
		LIST_FOREACH(p, &pg->pg_members, p_pglist) {
			if (p->p_pid <= 1 || (p->p_flag & P_SYSTEM) ||
			    !cansignal(cp, p, sig))
				continue;
			nfound++;
			if (sig)
				psignal(p, sig);
		}
	}
	return nfound ? 0 : ESRCH;
}

int
sys_kill(struct proc *cp, uint64_t *args, register_t *retval)
{
	int pid = (int)args[0], sig = (int)args[1];
	struct proc *p;

	if (sig < 0 || sig >= NSIG)
		return EINVAL;
	if (pid > 0) {
		if ((p = pfind(pid)) == NULL)
			return ESRCH;
		if (!cansignal(cp, p, sig))
			return EPERM;
		if (sig)
			psignal(p, sig);
		return 0;
	}
	if (pid == -1)
		return killpg1(cp, sig, 0, 1);
	return killpg1(cp, sig, -pid, 0);
}

/* OpenBSD thrkill(tid, sig, tcb): single-threaded, so tid 0/self only. */
int
sys_thrkill(struct proc *p, uint64_t *args, register_t *retval)
{
	int tid = (int)args[0], sig = (int)args[1];

	if (sig < 0 || sig >= NSIG)
		return EINVAL;
	if (tid != 0 && tid != p->p_pid + 100000)
		return ESRCH;
	if (sig)
		psignal(p, sig);
	return 0;
}
