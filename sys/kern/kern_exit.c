/*
 * exit(), __threxit(), wait(), single-threading and the thread reaper.
 *
 * A thread that exits leaves its process's thread list and puts itself
 * on deadproc; the reaper frees its kernel stack once it is off its CPU.
 * The main thread exits last (it waits in "thrdeath" for the others) and
 * tears the process down, so ps_mainproc stays valid while the process
 * lives, as in OpenBSD.  The process itself is freed by wait4.
 */
#include <sys/systm.h>
#include <sys/malloc.h>
#include <sys/proc.h>
#include <sys/uio.h>
#include <sys/ktrace.h>
#include <sys/file.h>
#include <sys/filedesc.h>
#include <sys/vnode.h>
#include <sys/wait.h>
#include <sys/resource.h>
#include <sys/lock.h>
#include <sys/tty.h>
#include <sys/ptrace.h>
#include <sys/sem.h>		/* wave1-ipc */
#include <machine/cpu.h>
#include <machine/cpufunc.h>
#include <machine/intr.h>
#include <uvm/uvm_extern.h>

static struct threadlist deadproc = TAILQ_HEAD_INITIALIZER(deadproc);

int
sys_exit(struct proc *p, uint64_t *args, register_t *retval)
{
	exit1(p, W_EXITCODE((int)args[0] & 0xff, 0), EXIT_NORMAL);
}

/*
 * __threxit(notdead): *notdead is zeroed once the thread is gone from
 * user space, telling librthread its stack can be reused.
 */
int
sys___threxit(struct proc *p, uint64_t *args, register_t *retval)
{
	pid_t *notdead = (pid_t *)args[0];
	pid_t zero = 0;

	if (notdead != NULL)
		(void)copyout(&zero, notdead, sizeof(zero));
	exit1(p, W_EXITCODE(0, 0), EXIT_THREAD);
}

/* Off the CPU for good; the reaper frees what is left. */
static __dead void
thread_die(struct proc *p)
{
	cpu_user_detach();
	kernel_lock_release_all();
	spin_lock(&sched_lock);
	p->p_stat = SDEAD;
	TAILQ_INSERT_TAIL(&deadproc, p, p_runq);
	wakeup_locked(&deadproc);
	mi_switch();
	panic("dead thread ran");
}

static void
process_teardown(struct proc *p)
{
	struct process *pr = p->p_p, *qr, *nqr;

	if (pr == initprocess)
		panic("init died (status %#x)", pr->ps_xstat);
	timerclear(&pr->ps_itimer.it_value);
	pr->ps_alarm_tick = 0;
	sigio_dispose(&pr->ps_sigio);	/* SIGIO registrations die with it */

	/* session leader: hang up the terminal */
	if (pr->ps_pgrp && pr->ps_pgrp->pg_session->s_leader == pr) {
		struct session *sp = pr->ps_pgrp->pg_session;
		if (sp->s_ttyp && sp->s_ttyp->t_session == sp) {
			if (sp->s_ttyp->t_pgrp)
				pgsignal(sp->s_ttyp->t_pgrp, SIGHUP, 1);
			if (sp->s_ttyp->t_start)	/* wave1-ipc: pty */
				ttyrevoke(sp->s_ttyp->t_dev, p);
			sp->s_ttyp->t_pgrp = NULL;
			sp->s_ttyp->t_session = NULL;
		}
		if (sp->s_ttyvp) {
			vrele(sp->s_ttyvp);
			sp->s_ttyvp = NULL;
		}
		sp->s_leader = NULL;
	}

	semexit(p);		/* wave1-ipc: SysV SEM_UNDO */
	ktrcleartrace(pr);	/* drop the trace file */
	if (pr->ps_fd) {
		fdfree(pr->ps_fd, p);
		pr->ps_fd = p->p_fd = NULL;
	}
	if (pr->ps_cwd)
		vrele(pr->ps_cwd);
	if (pr->ps_root)
		vrele(pr->ps_root);
	if (pr->ps_textvp)
		vrele(pr->ps_textvp);
	pr->ps_cwd = pr->ps_root = pr->ps_textvp = NULL;

	if (pr->ps_vmspace) {
		/* no TTBR0 walks of tables that are about to be freed */
		cpu_user_detach();
		uvmspace_free(pr->ps_vmspace);
		pr->ps_vmspace = p->p_vmspace = NULL;
	}

	if (pr->ps_pgrp)
		fixjobc(pr, pr->ps_pgrp, 0);

	/* our tracees: detach and kill them, as OpenBSD does (a tracee
	 * left stopped with nobody to resume it is worse) */
	for (qr = LIST_FIRST(&pr->ps_children); qr; qr = nqr) {
		nqr = LIST_NEXT(qr, ps_sibling);
		if ((qr->ps_flags & PS_TRACED) && qr->ps_opptr != pr &&
		    !(qr->ps_flags & PS_ZOMBIE)) {
			process_untrace(qr);
			prsignal(qr, SIGKILL);
		}
	}
	/* traced by someone else: our real parent reaps us */
	if ((pr->ps_flags & PS_TRACED) && pr->ps_opptr != NULL &&
	    pr->ps_opptr != pr->ps_pptr)
		process_untrace(pr);
	pr->ps_flags &= ~PS_TRACED;

	/* give children to init */
	for (qr = LIST_FIRST(&pr->ps_children); qr; qr = nqr) {
		nqr = LIST_NEXT(qr, ps_sibling);
		LIST_REMOVE(qr, ps_sibling);
		qr->ps_pptr = initprocess;
		LIST_INSERT_HEAD(&initprocess->ps_children, qr, ps_sibling);
		if (qr->ps_flags & PS_ZOMBIE)
			wakeup(initprocess);
	}

	LIST_REMOVE(pr, ps_list);
	LIST_INSERT_HEAD(&zombprocess, pr, ps_list);
	pr->ps_flags |= PS_ZOMBIE;
	pr->ps_siglist = 0;

	if (pr->ps_flags & PS_PPWAIT) {
		pr->ps_flags &= ~PS_PPWAIT;	/* vfork parent resumes */
		wakeup(pr->ps_pptr);
	}
	if (pr->ps_pptr == &process0 ||
	    (pr->ps_pptr->ps_sigacts->ps_flags & SAS_NOCLDWAIT)) {
		/* parent does not want zombies (or is the kernel): init reaps */
		struct process *ppr = pr->ps_pptr;
		LIST_REMOVE(pr, ps_sibling);
		pr->ps_pptr = initprocess;
		LIST_INSERT_HEAD(&initprocess->ps_children, pr, ps_sibling);
		if (LIST_EMPTY(&ppr->ps_children))
			wakeup(ppr);
	}
	/* EVFILT_PROC NOTE_EXIT watchers get the wait status */
	pr->ps_xexit = WEXITSTATUS(pr->ps_xstat);
	pr->ps_xsig = WTERMSIG(pr->ps_xstat);
	knote_processexit(pr);
	prsignal(pr->ps_pptr, SIGCHLD);
	wakeup(pr->ps_pptr);
}

void
exit1(struct proc *p, int xstat, int flags)
{
	struct process *pr = p->p_p;

	p->p_flag |= P_WEXIT;
	p->p_sigmask = ~0U;
	if (!P_HASSIBLING(p))
		flags = EXIT_NORMAL;
	else if (flags == EXIT_NORMAL && single_thread_set(p, SINGLE_EXIT))
		flags = EXIT_THREAD;	/* another thread is exiting or execing */

	if (flags == EXIT_NORMAL && !(pr->ps_flags & PS_EXITING)) {
		pr->ps_flags |= PS_EXITING;
		pr->ps_xstat = xstat;
		if (pr->ps_flags & PS_PPWAIT) {
			pr->ps_flags &= ~PS_PPWAIT;
			wakeup(pr->ps_pptr);
		}
	}

	TAILQ_REMOVE(&pr->ps_threads, p, p_thr_link);
	pr->ps_threadcnt--;
	LIST_REMOVE(p, p_list);
	p->p_siglist = 0;
	wakeup(&pr->ps_single);		/* single_thread_set counts us out */

	if (p->p_flag & P_THREAD) {
		if (pr->ps_threadcnt == 0)
			wakeup(&pr->ps_threads);
		thread_die(p);
	}

	/* main thread: it has the pid and the rest, so it goes last */
	while (pr->ps_threadcnt > 0)
		tsleep(&pr->ps_threads, 0, "thrdeath", 0);
	if (!(pr->ps_flags & PS_EXITING)) {
		pr->ps_flags |= PS_EXITING;
		pr->ps_xstat = xstat;
	}
	process_teardown(p);
	thread_die(p);
}

/* A kernel thread ends itself (taskq_destroy); init reaps the process. */
void
kthread_exit(void)
{
	exit1(curproc, 0, EXIT_NORMAL);
}

/* ---------------- single-threading ---------------- */

/* Get thread q (not curproc) to the kernel boundary soon. sched_lock held. */
static void
single_kick(struct proc *q)
{
	if (q->p_stat == SSTOP && !(q->p_flag & P_SUSPSINGLE))
		setrunnable_locked(q);
	if (q->p_stat == SSLEEP && (q->p_flag & P_SINTR))
		unsleep(q);
	else if (q->p_stat == SONPROC)
		sched_kick(q);
}

/*
 * Make p the only running thread of its process.  SINGLE_UNWIND parks
 * the others at the kernel boundary (single_thread_clear lets them go);
 * SINGLE_EXIT makes them exit.  Returns EINTR if another thread already
 * owns the process (it is exiting or execing, and p must unwind too).
 */
int
single_thread_set(struct proc *p, int mode)
{
	struct process *pr = p->p_p;
	struct proc *q;
	int busy;

	if (pr->ps_single != NULL && pr->ps_single != p)
		return EINTR;
	pr->ps_single = p;
	pr->ps_flags &= ~(PS_SINGLEEXIT | PS_SINGLEUNWIND);
	pr->ps_flags |= mode == SINGLE_EXIT ? PS_SINGLEEXIT : PS_SINGLEUNWIND;
	for (;;) {
		busy = 0;
		spin_lock(&sched_lock);
		TAILQ_FOREACH(q, &pr->ps_threads, p_thr_link) {
			if (q == p)
				continue;
			if (q->p_flag & P_SUSPSINGLE) {
				if (mode != SINGLE_EXIT)
					continue;	/* parked */
				q->p_flag &= ~P_SUSPSINGLE;
				setrunnable_locked(q);
			}
			busy++;
			single_kick(q);
		}
		spin_unlock(&sched_lock);
		if (busy == 0)
			return 0;
		/* parking and exiting threads wake us, under the giant lock */
		tsleep(&pr->ps_single, 0, "single", hz / 10);
	}
}

void
single_thread_clear(struct proc *p)
{
	struct process *pr = p->p_p;
	struct proc *q;

	KASSERT(pr->ps_single == p);
	pr->ps_single = NULL;
	pr->ps_flags &= ~(PS_SINGLEEXIT | PS_SINGLEUNWIND);
	spin_lock(&sched_lock);
	TAILQ_FOREACH(q, &pr->ps_threads, p_thr_link)
		if (q != p && (q->p_flag & P_SUSPSINGLE)) {
			q->p_flag &= ~P_SUSPSINGLE;
			setrunnable_locked(q);
		}
	spin_unlock(&sched_lock);
}

/*
 * Another thread is single-threading us.  Deep in the kernel (an
 * interruptible sleep) that means unwinding with EINTR; at the kernel
 * boundary (userret, giant lock held) it means exiting or parking.
 */
int
single_thread_check(struct proc *p, int deep)
{
	struct process *pr = p->p_p;
	int depth;

	while (pr->ps_single != NULL && pr->ps_single != p) {
		if (deep)
			return EINTR;
		if (pr->ps_flags & PS_SINGLEEXIT)
			exit1(p, 0, EXIT_THREAD);
		/* park until single_thread_clear or a switch to EXIT */
		p->p_flag |= P_SUSPSINGLE;
		wakeup(&pr->ps_single);
		spin_lock(&sched_lock);
		if (p->p_flag & P_SUSPSINGLE) {
			p->p_stat = SSTOP;
			depth = kernel_lock_release_all();
			mi_switch();
			spin_unlock(&sched_lock);
			kernel_lock_reacquire(depth);
		} else
			spin_unlock(&sched_lock);
	}
	return 0;
}

/* ---------------- wait ---------------- */

static void
process_zap(struct process *pr)
{
	leavepgrp(pr);
	LIST_REMOVE(pr, ps_list);
	LIST_REMOVE(pr, ps_sibling);
	crfree(pr->ps_ucred);
	if (pr->ps_sigacts != process0.ps_sigacts)
		free(pr->ps_sigacts, M_DEVBUF, sizeof(struct sigacts));
	nprocs--;
	process_free(pr);
}

static void
ticks2tv(uint64_t t, struct timeval *tv)
{
	tv->tv_sec = t / hz;
	tv->tv_usec = (t % hz) * (1000000 / hz);
}

int
sys_wait4(struct proc *q, uint64_t *args, register_t *retval)
{
	pid_t pid = (pid_t)args[0];
	int *ustatus = (int *)args[1];
	int options = (int)args[2];
	struct rusage *uru = (struct rusage *)args[3];
	struct process *qr = q->p_p, *pr;
	int nfound, err;

	if (options & ~(WUNTRACED | WNOHANG | WCONTINUED))
		return EINVAL;
	for (;;) {
		nfound = 0;
		LIST_FOREACH(pr, &qr->ps_children, ps_sibling) {
			if (pid != WAIT_ANY && pr->ps_pid != pid &&
			    (pid != 0 || pr->ps_pgrp != qr->ps_pgrp) &&
			    (pid >= 0 || pr->ps_pgrp == NULL ||
			    pr->ps_pgrp->pg_id != -pid))
				continue;
			nfound++;
			if (pr->ps_flags & PS_ZOMBIE) {
				retval[0] = pr->ps_pid;
				if (ustatus && (err = copyout(&pr->ps_xstat,
				    ustatus, sizeof(int))))
					return err;
				if (uru) {
					struct rusage ru;
					memset(&ru, 0, sizeof(ru));
					ticks2tv(pr->ps_uticks, &ru.ru_utime);
					ticks2tv(pr->ps_sticks, &ru.ru_stime);
					if ((err = copyout(&ru, uru, sizeof(ru))))
						return err;
				}
				qr->ps_cuticks += pr->ps_uticks + pr->ps_cuticks;
				qr->ps_csticks += pr->ps_sticks + pr->ps_csticks;
				process_zap(pr);
				return 0;
			}
			/* a tracer sees its tracee's stops without asking */
			if ((pr->ps_flags & PS_STOPPED) &&
			    !(pr->ps_flags & PS_WAITED) &&
			    ((options & WUNTRACED) ||
			    (pr->ps_flags & PS_TRACED))) {
				int st = W_STOPCODE(pr->ps_xstat);
				pr->ps_flags |= PS_WAITED;
				retval[0] = pr->ps_pid;
				if (ustatus)
					return copyout(&st, ustatus, sizeof(st));
				return 0;
			}
			if ((options & WCONTINUED) &&
			    (pr->ps_flags & PS_CONTINUED)) {
				int st = _WCONTINUED;
				pr->ps_flags &= ~PS_CONTINUED;
				retval[0] = pr->ps_pid;
				if (ustatus)
					return copyout(&st, ustatus, sizeof(st));
				return 0;
			}
		}
		if (nfound == 0)
			return ECHILD;
		if (options & WNOHANG) {
			retval[0] = 0;
			return 0;
		}
		if ((err = tsleep(qr, PCATCH, "wait", 0)) != 0)
			return err;
	}
}

/* ---------------- reaper ---------------- */

/* Reap zombies whose parent is the kernel (kernel threads). */
void
proc_reap(void)
{
	struct process *pr, *npr;

	for (pr = LIST_FIRST(&process0.ps_children); pr; pr = npr) {
		npr = LIST_NEXT(pr, ps_sibling);
		if (pr->ps_flags & PS_ZOMBIE)
			process_zap(pr);
	}
}

/*
 * Free dead threads.  Taking sched_lock guarantees each one has
 * finished switching away (it held sched_lock across its last switch).
 */
static void
reaper(void *arg)
{
	struct threadlist list;
	struct proc *p;

	KERNEL_LOCK();
	for (;;) {
		TAILQ_INIT(&list);
		spin_lock(&sched_lock);
		TAILQ_CONCAT(&list, &deadproc, p_runq);
		spin_unlock(&sched_lock);
		while ((p = TAILQ_FIRST(&list)) != NULL) {
			TAILQ_REMOVE(&list, p, p_runq);
			if (p->p_ucred)
				crfree(p->p_ucred);
			thread_free(p);
		}
		proc_reap();
		/* a death between the check and the sleep waits a second */
		tsleep(&deadproc, 0, "reaper", hz);
	}
}

void
reaper_start(void)
{
	kthread_create(reaper, NULL, "reaper");
}
