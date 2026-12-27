/*
 * Signals, after 4.4BSD: psignal() posts, issignal() decides at a safe
 * point (userret or an interruptible sleep), postsig() delivers.
 */
#include <sys/systm.h>
#include <sys/malloc.h>
#include <sys/proc.h>
#include <sys/pledge.h>
#include <sys/uio.h>
#include <sys/ktrace.h>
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
siginit(struct sigacts *ps)
{
	memset(ps, 0, sizeof(*ps));
	for (int i = 1; i < NSIG; i++)
		if (sigprop[i] & SA_IGNORE && i != SIGCONT)
			ps->ps_sigignore |= sigmask(i);
}

/* exec: caught signals revert to default; ignored stay ignored. */
void
execsigs(struct proc *p)
{
	struct process *pr = p->p_p;
	struct sigacts *ps = pr->ps_sigacts;

	mtx_enter(&pr->ps_mtx);
	for (int i = 1; i < NSIG; i++) {
		if (ps->ps_sigcatch & sigmask(i)) {
			ps->ps_sigcatch &= ~sigmask(i);
			if (sigprop[i] & SA_IGNORE) {
				if (i != SIGCONT)
					ps->ps_sigignore |= sigmask(i);
				p->p_siglist &= ~sigmask(i);
				pr->ps_siglist &= ~sigmask(i);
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
	mtx_leave(&pr->ps_mtx);
	p->p_sigstk.ss_flags = SS_DISABLE;
	p->p_sigstk.ss_size = 0;
	p->p_sigstk.ss_sp = NULL;
}

/* Pending for p: its own signals and the process's undirected ones. */
static inline sigset_t
sigpending_of(struct proc *p)
{
	return p->p_siglist | p->p_p->ps_siglist;
}

/* ps_mtx held */
static void
sigclear_all(struct process *pr, sigset_t mask)
{
	struct proc *q;

	MUTEX_ASSERT_LOCKED(&pr->ps_mtx);
	pr->ps_siglist &= ~mask;
	TAILQ_FOREACH(q, &pr->ps_threads, p_thr_link)
		q->p_siglist &= ~mask;
}

/*
 * Thread to take a process-directed signal: one waiting for it in
 * sigwait, else the hint (the sender, when it signals its own process),
 * else any thread not blocking it.  NULL: all block it.
 */
/* ps_mtx held */
static struct proc *
sig_target(struct process *pr, struct proc *hint, int sig)
{
	sigset_t mask = sigmask(sig);
	struct proc *q;

	TAILQ_FOREACH(q, &pr->ps_threads, p_thr_link)
		if (q->p_sigdivert & mask)
			return q;
	if (hint && hint->p_p == pr && !(hint->p_flag & P_WEXIT) &&
	    !(hint->p_sigmask & mask))
		return hint;
	TAILQ_FOREACH(q, &pr->ps_threads, p_thr_link)
		if (!(q->p_sigmask & mask))
			return q;
	return NULL;
}

/* SIGCONT (or SIGKILL): let the threads of a stopped process run. */
static void process_continue(struct process *);
static void sigtake(struct proc *, int, siginfo_t *);

/* ptrace: the tracer resumes its stopped tracee (no SIGCONT semantics) */
void
process_resume(struct process *pr)
{
	mtx_enter(&pr->ps_mtx);
	process_continue(pr);
	mtx_leave(&pr->ps_mtx);
}

/* ps_mtx held */
static void
process_continue(struct process *pr)
{
	struct proc *q;

	MUTEX_ASSERT_LOCKED(&pr->ps_mtx);
	PSFLAG_CLR(pr, PS_STOPPED);
	spin_lock(&sched_lock);
	TAILQ_FOREACH(q, &pr->ps_threads, p_thr_link)
		if (q->p_flag & P_SUSPSIG) {
			PFLAG_CLR(q, P_SUSPSIG);
			if (q->p_stat == SSTOP)
				setrunnable_locked(q);
			/* asleep again: signals that came while stopped */
			if (q->p_stat == SSLEEP && (q->p_flag & P_SINTR) &&
			    (sigpending_of(q) & ~q->p_sigmask))
				unsleep(q);
		}
	spin_unlock(&sched_lock);
}

/*
 * Post sig to process pr.  type STHREAD: to thread p itself (thrkill,
 * faults); SPROCESS: to a thread chosen by sig_target, p (may be NULL)
 * being the preferred one.
 *
 * Takes proctree_mtx (unless the caller holds it: pgsignal, kill) for
 * the group's job-control state and the parent, then pr's ps_mtx.  The
 * caller keeps pr alive: it is its own process, or it holds proctree_mtx
 * or a process_hold.  Never sleeps.
 */
static void
ptsignal_info(struct process *pr, struct proc *p, int sig, siginfo_t *si,
    int type)
{
	struct sigacts *ps = pr->ps_sigacts;
	struct proc *q;
	int prop, tree, notify = 0;
	sigset_t mask;
	siginfo_t *sip;

	if (sig <= 0 || sig >= NSIG)
		return;
	if (pr->ps_flags & (PS_ZOMBIE | PS_SYSTEM | PS_EXITING))
		return;
	/* EVFILT_SIGNAL sees every signal, ignored ones too (as OpenBSD) */
	knote(&pr->ps_klist, NOTE_SIGNAL | sig);	/* takes ps_mtx itself */
	prop = sigprop[sig];
	mask = sigmask(sig);

	if ((tree = !mtx_owned(&proctree_mtx)))
		PROCTREE_LOCK();
	mtx_enter(&pr->ps_mtx);
	if (pr->ps_flags & (PS_ZOMBIE | PS_SYSTEM | PS_EXITING))
		goto out;
	if (type == STHREAD && (p == NULL || p->p_p != pr ||
	    (p->p_flag & P_WEXIT)))
		goto out;

	if (prop & SA_CONT)
		sigclear_all(pr, STOPSIGMASK);
	if (prop & SA_STOP) {
		sigclear_all(pr, sigmask(SIGCONT));
		/* tty stops to an orphaned group are discarded */
		if ((prop & SA_TTYSTOP) && pr->ps_pgrp &&
		    pr->ps_pgrp->pg_jobc == 0 &&
		    ps->ps_sigact[sig].sa_handler == SIG_DFL)
			goto out;
	}
	if ((ps->ps_sigignore & mask) && !(prop & SA_CONT))
		goto out;

	if (prop & SA_CONT) {
		if (pr->ps_flags & PS_STOPPED) {
			PSFLAG_SET(pr, PS_CONTINUED);
			process_continue(pr);
			/* job-control shells learn about it via WCONTINUED */
			notify = 1;
		}
		/* default SIGCONT: continuing was all there was to do */
		if ((ps->ps_sigignore & mask) ||
		    ps->ps_sigact[sig].sa_handler == SIG_DFL)
			goto out;
	}
	if (sig == SIGKILL && (pr->ps_flags & PS_STOPPED))
		process_continue(pr);

	q = type == STHREAD ? p : sig_target(pr, p, sig);
	if (q == NULL) {
		pr->ps_siglist |= mask;
		sip = &pr->ps_si[sig];
	} else {
		q->p_siglist |= mask;
		sip = &q->p_si[sig];
	}
	if (si)
		*sip = *si;
	else {
		memset(sip, 0, sizeof(*sip));
		sip->si_signo = sig;
		sip->si_code = SI_USER;
	}
	if (q == NULL)
		goto out;
	if (q->p_sigdivert & mask)
		wakeup(&q->p_sigdivert);

	spin_lock(&sched_lock);
	if (q->p_stat == SSLEEP && (q->p_flag & P_SINTR) &&
	    (!(q->p_sigmask & mask) || sig == SIGKILL))
		unsleep(q);
	else if (q->p_stat == SONPROC && q != curproc)
		sched_kick(q);		/* it checks at userret */
	spin_unlock(&sched_lock);
out:
	mtx_leave(&pr->ps_mtx);
	if (notify) {
		struct process *pp = pr->ps_pptr;

		if (!(pp->ps_sigacts->ps_flags & SAS_NOCLDSTOP))
			prsignal(pp, SIGCHLD);
		wakeup(pp);
	}
	if (tree)
		PROCTREE_UNLOCK();
}

void
psignal_info(struct proc *p, int sig, siginfo_t *si)
{
	ptsignal_info(p->p_p, p, sig, si, SPROCESS);
}

void
ptsignal(struct proc *p, int sig, int type)
{
	ptsignal_info(p->p_p, p, sig, NULL, type);
}

void
psignal(struct proc *p, int sig)
{
	ptsignal_info(p->p_p, p, sig, NULL, SPROCESS);
}

void
prsignal(struct process *pr, int sig)
{
	ptsignal_info(pr, NULL, sig, NULL, SPROCESS);
}

/*
 * Stop the calling thread for a job-control stop of its process.
 * Returns after SIGCONT.
 */
static void
thread_stop_self(struct proc *p)
{
	struct process *pr = p->p_p;

	spin_lock(&sched_lock);
	if (!(pr->ps_flags & PS_STOPPED)) {
		spin_unlock(&sched_lock);
		return;
	}
	/* stopped under sched_lock, as in tsleep: no lost SIGCONT */
	PFLAG_SET(p, P_SUSPSIG | P_WASSTOPPED);
	p->p_stat = SSTOP;
	mi_switch();
	spin_unlock(&sched_lock);
	PFLAG_CLR(p, P_SUSPSIG);
}

/*
 * Job-control stop of the whole process, by thread p taking signal sig.
 * Called with proctree_mtx and ps_mtx held since sig was taken off the
 * pending ones, returns without them.  In between the process would look
 * neither about to stop nor stopped: a SIGCONT or SIGKILL then found
 * nothing to continue, and the process stopped for good, SIGKILL pending.
 */
static void
proc_stop(struct proc *p, int sig)
{
	struct process *pr = p->p_p;
	struct proc *q;

	MUTEX_ASSERT_LOCKED(&proctree_mtx);
	MUTEX_ASSERT_LOCKED(&pr->ps_mtx);
	pr->ps_xstat = sig;
	PSFLAG_SET(pr, PS_STOPPED);
	PSFLAG_CLR(pr, (PS_WAITED | PS_CONTINUED));
	spin_lock(&sched_lock);
	TAILQ_FOREACH(q, &pr->ps_threads, p_thr_link) {
		if (q == p)
			continue;
		if (q->p_stat == SSLEEP && (q->p_flag & P_SINTR)) {
			/* stays on the sleep queue: no wakeup is lost */
			q->p_stat = SSTOP;
			PFLAG_SET(q, P_SUSPSIG);
		} else if (q->p_stat == SONPROC)
			sched_kick(q);
	}
	spin_unlock(&sched_lock);
	mtx_leave(&pr->ps_mtx);
	if (!(pr->ps_pptr->ps_sigacts->ps_flags & SAS_NOCLDSTOP))
		prsignal(pr->ps_pptr, SIGCHLD);
	wakeup(pr->ps_pptr);
	PROCTREE_UNLOCK();
	thread_stop_self(p);
}

/* At the kernel boundary: stop if the process was stopped meanwhile. */
void
proc_stop_check(struct proc *p)
{
	if ((p->p_p->ps_flags & PS_STOPPED) && !(p->p_flag & P_SYSTEM) &&
	    !(sigpending_of(p) & sigmask(SIGKILL)))
		thread_stop_self(p);
}

/*
 * Return the next signal to act on, or 0.  Default-stop and default-
 * ignore signals are handled here.
 */
int
cursig(struct proc *p)
{
	struct process *pr = p->p_p;
	struct sigacts *ps = pr->ps_sigacts;

	for (;;) {
		sigset_t pend;
		int sig, prop;

		proc_stop_check(p);
		/* nothing to act on: no locks (sleeps check this a lot) */
		if (!(sigpending_of(p) & ~p->p_sigmask))
			return 0;
		PROCTREE_LOCK();	/* pg_jobc */
		mtx_enter(&pr->ps_mtx);
		pend = sigpending_of(p) & ~p->p_sigmask;
		if (pr->ps_flags & PS_PPWAIT)
			pend &= ~STOPSIGMASK;
		if (pend == 0) {
			mtx_leave(&pr->ps_mtx);
			PROCTREE_UNLOCK();
			return 0;
		}
		sig = __builtin_ffs(pend);
		prop = sigprop[sig];

		/*
		 * Traced: every signal but SIGKILL stops the process for the
		 * tracer first, ignored ones included.  It resumes with the
		 * signal the tracer chose (ps_ptsig, 0 = none), which is then
		 * handled normally (p_ptpass keeps it from trapping again).
		 */
		if ((pr->ps_flags & PS_TRACED) && sig != SIGKILL &&
		    !(pr->ps_flags & PS_PPWAIT)) {
			if (p->p_ptpass == sig)
				p->p_ptpass = 0;
			else {
				siginfo_t si;
				sigtake(p, sig, &si);
				pr->ps_ptsig = sig;
				proc_stop(p, sig);	/* unlocks both */
				mtx_enter(&pr->ps_mtx);
				if (!(pr->ps_flags & PS_TRACED) &&
				    pr->ps_ptsig == 0) {
					mtx_leave(&pr->ps_mtx);
					continue;	/* detached, dropped */
				}
				sig = pr->ps_ptsig;
				pr->ps_ptsig = 0;
				if (sig == 0) {
					mtx_leave(&pr->ps_mtx);
					continue;
				}
				p->p_siglist |= sigmask(sig);
				p->p_si[sig] = si;
				p->p_si[sig].si_signo = sig;
				p->p_ptpass = sig;
				mtx_leave(&pr->ps_mtx);
				continue;
			}
		}

		if (ps->ps_sigignore & sigmask(sig)) {
			p->p_siglist &= ~sigmask(sig);
			pr->ps_siglist &= ~sigmask(sig);
			mtx_leave(&pr->ps_mtx);
			PROCTREE_UNLOCK();
			continue;
		}
		if (ps->ps_sigact[sig].sa_handler == SIG_DFL) {
			if (pr->ps_pid <= 1 && sig != SIGKILL) {
				p->p_siglist &= ~sigmask(sig);	/* init */
				pr->ps_siglist &= ~sigmask(sig);
				mtx_leave(&pr->ps_mtx);
				PROCTREE_UNLOCK();
				continue;
			}
			if (prop & SA_STOP) {
				int orphan;

				p->p_siglist &= ~sigmask(sig);
				pr->ps_siglist &= ~sigmask(sig);
				orphan = (prop & SA_TTYSTOP) && pr->ps_pgrp &&
				    pr->ps_pgrp->pg_jobc == 0;
				if (!orphan) {
					proc_stop(p, sig);	/* unlocks both */
					continue;
				}
				mtx_leave(&pr->ps_mtx);
				PROCTREE_UNLOCK();
				continue;
			}
			if (prop & SA_IGNORE) {
				p->p_siglist &= ~sigmask(sig);
				pr->ps_siglist &= ~sigmask(sig);
				mtx_leave(&pr->ps_mtx);
				PROCTREE_UNLOCK();
				continue;
			}
		}
		mtx_leave(&pr->ps_mtx);
		PROCTREE_UNLOCK();
		return sig;
	}
}

int
issignal(struct proc *p)
{
	return cursig(p);
}

/*
 * With sched_lock held, on the way into an interruptible sleep: is there
 * anything for sleep_signal_check(), or a signal that sigwait diverted?
 * As cursig(), it leaves a vfork child's stops alone, or a sleep that
 * looks until there is nothing left would never begin.
 */
int
sleep_interrupted(struct proc *p)
{
	struct process *pr = p->p_p;
	sigset_t pend = sigpending_of(p) & (~p->p_sigmask | p->p_sigdivert);

	if (pr->ps_flags & PS_PPWAIT)
		pend &= ~STOPSIGMASK;
	return pend != 0 || (pr->ps_flags & PS_STOPPED) ||
	    (pr->ps_single != NULL && pr->ps_single != p);
}

/*
 * Before and after an interruptible sleep: single-threading, a stop, or
 * a signal to act on end it.  Having been stopped before the sleep also
 * ends it (ERESTART): a wakeup may have come and gone meanwhile.
 */
int
sleep_signal_check(struct proc *p)
{
	int err, sig;

	if ((err = single_thread_check(p, 1)) != 0)
		return err;
	PFLAG_CLR(p, P_WASSTOPPED);
	if ((sig = cursig(p)) != 0)
		return (p->p_p->ps_sigacts->ps_sigact[sig].sa_flags &
		    SA_RESTART) ? ERESTART : EINTR;
	if (p->p_flag & P_WASSTOPPED) {
		PFLAG_CLR(p, P_WASSTOPPED);
		return ERESTART;
	}
	return single_thread_check(p, 1);
}

/* Take pending sig off p (or its process), returning its info.  ps_mtx held. */
static void
sigtake(struct proc *p, int sig, siginfo_t *si)
{
	struct process *pr = p->p_p;

	MUTEX_ASSERT_LOCKED(&pr->ps_mtx);
	if (p->p_siglist & sigmask(sig)) {
		*si = p->p_si[sig];
		p->p_siglist &= ~sigmask(sig);
	} else {
		*si = pr->ps_si[sig];
		pr->ps_siglist &= ~sigmask(sig);
	}
}

void
postsig(struct proc *p, int sig)
{
	struct process *pr = p->p_p;
	struct sigacts *ps = pr->ps_sigacts;
	struct sigaction *sa = &ps->ps_sigact[sig], act;
	siginfo_t si;
	sigset_t returnmask;
	int info;

	/* the action as it is now; sendsig's copyout runs with no lock */
	mtx_enter(&pr->ps_mtx);
	sigtake(p, sig, &si);
	act = *sa;
	info = (ps->ps_siginfo & sigmask(sig)) != 0;
	mtx_leave(&pr->ps_mtx);
	if (act.sa_handler == SIG_DFL)
		sigexit(p, sig);
	if (p->p_flag & P_SIGSUSPEND) {
		returnmask = p->p_oldmask;
		PFLAG_CLR(p, P_SIGSUSPEND);
	} else
		returnmask = p->p_sigmask;
	if (KTRPOINT(p, KTR_PSIG))
		ktrpsig(p, sig, act.sa_handler, returnmask, si.si_code, &si);
	sendsig(p, sig, returnmask, info ? &si : NULL);
	mtx_enter(&pr->ps_mtx);
	p->p_sigmask |= act.sa_mask & ~CANTMASK;
	if (!(ps->ps_signodefer & sigmask(sig)))
		p->p_sigmask |= sigmask(sig);
	if (ps->ps_sigreset & sigmask(sig)) {
		sa->sa_handler = SIG_DFL;
		ps->ps_sigcatch &= ~sigmask(sig);
		if (sig != SIGCONT && (sigprop[sig] & SA_IGNORE))
			ps->ps_sigignore |= sigmask(sig);
	}
	mtx_leave(&pr->ps_mtx);
}

/* SIGABRT that nothing catches or blocks, for pledge(2) */
void
sigabort(struct proc *p)
{
	struct sigacts *ps = p->p_p->ps_sigacts;

	mtx_enter(&p->p_p->ps_mtx);
	ps->ps_sigact[SIGABRT].sa_handler = SIG_DFL;
	ps->ps_sigcatch &= ~sigmask(SIGABRT);
	ps->ps_sigignore &= ~sigmask(SIGABRT);
	p->p_sigmask &= ~sigmask(SIGABRT);
	mtx_leave(&p->p_p->ps_mtx);
	ptsignal_info(p->p_p, p, SIGABRT, NULL, STHREAD);
}

void
sigexit(struct proc *p, int sig)
{
	int core = (sigprop[sig] & SA_CORE) ? WCOREFLAG : 0;

	if (sig == SIGSEGV || sig == SIGBUS || sig == SIGILL) {
		/* where: the PC and, for aborts, the faulting address */
		struct trapframe *tf = p->p_tf;
		printf("pid %d (%s): signal %d at pc %#llx far %#llx\n",
		    p->p_p->ps_pid, p->p_p->ps_comm, sig,
		    tf ? (unsigned long long)tf->tf_elr : 0ULL,
		    tf ? (unsigned long long)tf->tf_far : 0ULL);
	}
	(void)core;	/* no core dumps (yet) */
	exit1(p, W_EXITCODE(0, sig), EXIT_NORMAL);
}

/* Synchronous fault in user mode: to the faulting thread. */
void
trapsignal_fault(struct trapframe *tf, int sig, int code)
{
	struct proc *p = curproc;
	struct sigacts *ps = p->p_p->ps_sigacts;
	siginfo_t si;

	memset(&si, 0, sizeof(si));
	si.si_signo = sig;
	si.si_code = code;
	si.si_addr = (void *)tf->tf_far;
	mtx_enter(&p->p_p->ps_mtx);
	if ((p->p_sigmask & sigmask(sig)) ||
	    (ps->ps_sigignore & sigmask(sig)) ||
	    ps->ps_sigact[sig].sa_handler == SIG_DFL) {
		/* cannot be handled: unblock and kill */
		p->p_sigmask &= ~sigmask(sig);
		ps->ps_sigignore &= ~sigmask(sig);
		ps->ps_sigact[sig].sa_handler = SIG_DFL;
	}
	mtx_leave(&p->p_p->ps_mtx);
	ptsignal_info(p->p_p, p, sig, &si, STHREAD);
}

/*
 * Return to user mode: honour reschedule requests, single-threading,
 * job-control stops and signals.
 */
void
userret(struct trapframe *tf)
{
	struct proc *p = curproc;
	struct process *pr = p->p_p;
	struct cpu_info *ci;
	int sig;

again:
	if (pr->ps_single != NULL || (pr->ps_flags & PS_STOPPED) ||
	    (sigpending_of(p) & ~p->p_sigmask)) {
		do {
			single_thread_check(p, 0);
			while ((sig = cursig(p)) != 0)
				postsig(p, sig);
		} while (pr->ps_single != NULL && pr->ps_single != p);
	}
	/*
	 * ptrace PT_STEP: MDSCR_EL1.SS arms the step for the eret, but must
	 * be clear otherwise (an eret with SS armed and SPSR.SS clear traps
	 * at once).  Interrupts stay off from here to the eret, so no other
	 * thread and no other CPU gets in between.  It goes last because a
	 * traced thread stops in the signal code above, and the tracer sets
	 * PT_STEP while it is stopped there.
	 */
	intr_off();
	/* not stuck: a tick rarely lands in a program that only makes calls */
	ci = curcpu();
	ci->ci_stall_ticks = 0;
	if (ci->ci_want_resched | ci->ci_loadregs) {
		if (ci->ci_want_resched) {
			intr_enable();
			sched_userret();	/* and who knows what's new */
			goto again;
		}
		cpu_regs_load();
	}
	{
		uint64_t m = READ_SPECIALREG(mdscr_el1);
		uint64_t want = (tf->tf_spsr >> 21) & 1;
		if ((m & 1) != want)
			WRITE_SPECIALREG(mdscr_el1, (m & ~1ULL) | want);
	}
}

/* ---------------- syscalls ---------------- */

/*
 * sigaction with kernel pointers: osa (if not NULL) gets the current
 * action, nsa (if not NULL) becomes the new one.  Also used by the
 * Linux rt_sigaction (sys_linux.c).
 */
int
setsigaction(struct proc *p, int sig, const struct sigaction *nsa,
    struct sigaction *osa)
{
	struct sigacts *ps = p->p_p->ps_sigacts;
	struct sigaction sa;
	sigset_t bit;

	if (sig <= 0 || sig >= NSIG)
		return EINVAL;
	bit = sigmask(sig);
	if (nsa != NULL && (sig == SIGKILL || sig == SIGSTOP) &&
	    nsa->sa_handler != SIG_DFL)
		return EINVAL;
	mtx_enter(&p->p_p->ps_mtx);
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
		*osa = sa;
	}
	if (nsa == NULL) {
		mtx_leave(&p->p_p->ps_mtx);
		return 0;
	}
	sa = *nsa;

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
		sigclear_all(p->p_p, bit);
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
	mtx_leave(&p->p_p->ps_mtx);
	return 0;
}

int
sys_sigaction(struct proc *p, uint64_t *args, register_t *retval)
{
	const struct sigaction *unsa = (const void *)args[1];
	struct sigaction *uosa = (void *)args[2];
	struct sigaction nsa, osa;
	int err;

	/* the old action is reported even when the new one is refused */
	if (uosa) {
		if ((err = setsigaction(p, (int)args[0], NULL, &osa)) != 0 ||
		    (err = copyout(&osa, uosa, sizeof(osa))) != 0)
			return err;
	}
	if (unsa == NULL)
		return uosa ? 0 : setsigaction(p, (int)args[0], NULL, NULL);
	if ((err = copyin(unsa, &nsa, sizeof(nsa))) != 0)
		return err;
	return setsigaction(p, (int)args[0], &nsa, NULL);
}

int
sys_sigprocmask(struct proc *p, uint64_t *args, register_t *retval)
{
	int how = (int)args[0];
	sigset_t mask = (sigset_t)args[1] & ~CANTMASK;

	if (how != SIG_BLOCK && how != SIG_UNBLOCK && how != SIG_SETMASK)
		return EINVAL;
	/* senders read it under ps_mtx to pick a thread */
	mtx_enter(&p->p_p->ps_mtx);
	retval[0] = p->p_sigmask;
	if (how == SIG_BLOCK)
		p->p_sigmask |= mask;
	else if (how == SIG_UNBLOCK)
		p->p_sigmask &= ~mask;
	else
		p->p_sigmask = mask;
	mtx_leave(&p->p_p->ps_mtx);
	return 0;
}

int
sys_sigpending(struct proc *p, uint64_t *args, register_t *retval)
{
	retval[0] = sigpending_of(p);
	return 0;
}

int
sys_sigsuspend(struct proc *p, uint64_t *args, register_t *retval)
{
	int err;

	mtx_enter(&p->p_p->ps_mtx);
	p->p_oldmask = p->p_sigmask;
	PFLAG_SET(p, P_SIGSUSPEND);
	p->p_sigmask = (sigset_t)args[0] & ~CANTMASK;
	mtx_leave(&p->p_p->ps_mtx);
	for (;;) {
		err = tsleep(&p->p_oldmask, PCATCH, "pause", 0);
		if (err == 0)
			continue;
		/* a stop and continue is not a reason to return */
		if (err == ERESTART && !(sigpending_of(p) & ~p->p_sigmask) &&
		    !(p->p_p->ps_single && p->p_p->ps_single != p))
			continue;
		break;
	}
	mtx_enter(&p->p_p->ps_mtx);
	if (!(sigpending_of(p) & ~p->p_sigmask)) {
		/* nothing to deliver (single-threading): undo the mask now */
		p->p_sigmask = p->p_oldmask;
		PFLAG_CLR(p, P_SIGSUSPEND);
	}
	mtx_leave(&p->p_p->ps_mtx);
	/* otherwise postsig restores p_oldmask through the signal frame */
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

/* proctree_mtx held (the sessions) */
static int
cansignal(struct proc *p, struct process *qr, int sig)
{
	struct ucred *a = p->p_ucred, *b;
	struct process *pr = p->p_p;
	int ok;

	PROCTREE_ASSERT();
	if (a->cr_uid == 0)
		return 1;
	mtx_enter(&qr->ps_mtx);		/* setuid replaces ps_ucred */
	b = qr->ps_ucred;
	ok = a->cr_ruid == b->cr_ruid || a->cr_uid == b->cr_ruid ||
	    a->cr_ruid == b->cr_svuid || a->cr_uid == b->cr_svuid;
	mtx_leave(&qr->ps_mtx);
	if (ok)
		return 1;
	if (sig == SIGCONT && pr->ps_pgrp && qr->ps_pgrp &&
	    pr->ps_pgrp->pg_session == qr->ps_pgrp->pg_session)
		return 1;
	return 0;
}

/* kill() to a process: prefer the calling thread when it is ours. */
static void
killsig(struct proc *cp, struct process *pr, int sig)
{
	ptsignal_info(pr, pr == cp->p_p ? cp : NULL, sig, NULL, SPROCESS);
}

/* proctree_mtx held */
static int
killpg1(struct proc *cp, int sig, int pgid, int all)
{
	struct process *pr;
	int nfound = 0;

	if (all) {
		LIST_FOREACH(pr, &allprocess, ps_list) {
			if (pr->ps_pid <= 1 || (pr->ps_flags & PS_SYSTEM) ||
			    pr == cp->p_p || !cansignal(cp, pr, sig))
				continue;
			nfound++;
			if (sig)
				killsig(cp, pr, sig);
		}
	} else {
		struct pgrp *pg = pgid == 0 ? cp->p_p->ps_pgrp : pgfind(pgid);
		if (pg == NULL)
			return ESRCH;
		LIST_FOREACH(pr, &pg->pg_members, ps_pglist) {
			if (pr->ps_pid <= 1 || (pr->ps_flags & PS_SYSTEM) ||
			    !cansignal(cp, pr, sig))
				continue;
			nfound++;
			if (sig)
				killsig(cp, pr, sig);
		}
	}
	return nfound ? 0 : ESRCH;
}

int
sys_kill(struct proc *cp, uint64_t *args, register_t *retval)
{
	int pid = (int)args[0], sig = (int)args[1];
	struct process *pr;

	int err = 0;

	if (sig < 0 || sig >= NSIG)
		return EINVAL;
	if ((err = pledge_kill(cp, pid)) != 0)
		return err;
	PROCTREE_LOCK();
	if (pid > 0) {
		if ((pr = prfind(pid)) == NULL)
			err = ESRCH;
		else if (!cansignal(cp, pr, sig))
			err = EPERM;
		else if (sig)
			killsig(cp, pr, sig);
	} else if (pid == -1)
		err = killpg1(cp, sig, 0, 1);
	else
		err = killpg1(cp, sig, -pid, 0);
	PROCTREE_UNLOCK();
	return err;
}

/*
 * thrkill(tid, sig, tcb): to one thread of the caller's process; tid 0
 * is the caller.  A non-NULL tcb must match the target's (pthread_kill
 * guards against a recycled tid with it).
 */
int
sys_thrkill(struct proc *p, uint64_t *args, register_t *retval)
{
	pid_t tid = (pid_t)args[0];
	int sig = (int)args[1];
	uint64_t tcb = args[2];
	struct proc *q;

	if (sig < 0 || sig >= NSIG)
		return EINVAL;
	int err = 0;

	PROCTREE_LOCK();	/* q stays a thread while it is held */
	if (tid == 0)
		q = p;
	else if ((q = tfind(tid)) == NULL || q->p_p != p->p_p ||
	    (q->p_flag & P_WEXIT))
		err = ESRCH;
	if (err == 0 && tcb != 0 && tcb != q->p_tcb)
		err = ESRCH;
	if (err == 0 && sig)
		ptsignal(q, sig, STHREAD);
	PROCTREE_UNLOCK();
	return err;
}

/*
 * __thrsigdivert(set, info, timeout): sigwait.  The signals in set are
 * blocked; a pending one is taken at once, otherwise we wait with
 * p_sigdivert set so that ptsignal hands the next one to us.
 */
int
sys___thrsigdivert(struct proc *p, uint64_t *args, register_t *retval)
{
	sigset_t mask = (sigset_t)args[0] & ~CANTMASK;
	siginfo_t *uinfo = (siginfo_t *)args[1];
	const struct timespec *uts = (const struct timespec *)args[2];
	uint64_t deadline = 0, now;
	struct timespec ts;
	siginfo_t si;
	sigset_t pend;
	int err, sig;

	if (uts != NULL) {
		if ((err = copyin(uts, &ts, sizeof(ts))) != 0)
			return err;
		if (ts.tv_sec < 0 || ts.tv_nsec < 0 ||
		    ts.tv_nsec >= 1000000000)
			return EINVAL;
		deadline = nsecuptime() + (uint64_t)ts.tv_sec * 1000000000ULL +
		    ts.tv_nsec;
	}
	for (;;) {
		mtx_enter(&p->p_p->ps_mtx);
		pend = sigpending_of(p) & mask;
		if (pend) {
			sig = __builtin_ffs(pend);
			sigtake(p, sig, &si);
			mtx_leave(&p->p_p->ps_mtx);
			if (uinfo && (err = copyout(&si, uinfo, sizeof(si))))
				return err;
			retval[0] = sig;
			return 0;
		}
		if (uts != NULL) {
			now = nsecuptime();
			if (now >= deadline) {
				mtx_leave(&p->p_p->ps_mtx);
				return EAGAIN;
			}
		}
		/*
		 * Senders see p_sigdivert under ps_mtx; one that posts after
		 * this is caught by the sleep's own check (it counts
		 * p_sigdivert) or wakes us.
		 */
		p->p_sigdivert = mask;
		mtx_leave(&p->p_p->ps_mtx);
		err = tsleep_nsec(&p->p_sigdivert, PCATCH, "sigwait",
		    uts ? deadline - now : 0);
		mtx_enter(&p->p_p->ps_mtx);
		p->p_sigdivert = 0;
		mtx_leave(&p->p_p->ps_mtx);
		if (err == EWOULDBLOCK)
			continue;	/* rechecks, then EAGAIN */
		if (err) {
			if (sigpending_of(p) & mask)
				continue;
			return err == ERESTART ? EINTR : err;
		}
	}
}
