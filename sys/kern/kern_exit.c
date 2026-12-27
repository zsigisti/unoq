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
	struct tty *revoke = NULL;
	struct vnode *ttyvp = NULL;

	if (pr == initprocess)
		panic("init died (status %#x)", pr->ps_xstat);
	mtx_enter(&pr->ps_mtx);
	timerclear(&pr->ps_itimer.it_value);
	pr->ps_alarm_tick = 0;
	mtx_leave(&pr->ps_mtx);
	/* session leader: hang up the terminal */
	PROCTREE_LOCK();
	sigio_dispose(&pr->ps_sigio);	/* SIGIO registrations die with it */
	if (pr->ps_pgrp && pr->ps_pgrp->pg_session->s_leader == pr) {
		struct session *sp = pr->ps_pgrp->pg_session;
		if (sp->s_ttyp && sp->s_ttyp->t_session == sp) {
			if (sp->s_ttyp->t_pgrp)
				pgsignal(sp->s_ttyp->t_pgrp, SIGHUP, 1);
			if (sp->s_ttyp->t_start)	/* wave1-ipc: pty */
				revoke = sp->s_ttyp;
			sp->s_ttyp->t_pgrp = NULL;
			sp->s_ttyp->t_session = NULL;
		}
		ttyvp = sp->s_ttyvp;
		sp->s_ttyvp = NULL;
		sp->s_leader = NULL;
	}
	PROCTREE_UNLOCK();
	/* both sleep: outside proctree_mtx */
	if (revoke)
		ttyrevoke(revoke->t_dev, p);
	if (ttyvp)
		vrele(ttyvp);

	semexit(p);		/* wave1-ipc: SysV SEM_UNDO */
	ktrcleartrace(pr);	/* drop the trace file */
	if (pr->ps_fd) {
		struct filedesc *fdp = pr->ps_fd;

		fdfree(fdp, p);		/* closes everything, as us */
		mtx_enter(&pr->ps_mtx);	/* KERN_FILE takes refs under it */
		pr->ps_fd = p->p_fd = NULL;
		mtx_leave(&pr->ps_mtx);
		fdrele(fdp);
	}
	unveil_destroy(pr);
	if (pr->ps_cwd)
		vrele(pr->ps_cwd);
	if (pr->ps_root)
		vrele(pr->ps_root);
	if (pr->ps_textvp)
		vrele(pr->ps_textvp);
	pr->ps_cwd = pr->ps_root = pr->ps_textvp = NULL;

	if (pr->ps_vmspace) {
		struct vmspace *vm;

		mtx_enter(&pr->ps_mtx);	/* ptrace takes references under it */
		vm = pr->ps_vmspace;
		pr->ps_vmspace = p->p_vmspace = NULL;
		mtx_leave(&pr->ps_mtx);
		/*
		 * No TTBR0 walks of tables that are about to be freed.  After
		 * p_vmspace is gone, or a switch would load them again.
		 */
		cpu_user_detach();
		uvmspace_free(vm);
	}

	/* EVFILT_PROC NOTE_EXIT watchers get the wait status (sleeps) */
	pr->ps_xexit = WEXITSTATUS(pr->ps_xstat);
	pr->ps_xsig = WTERMSIG(pr->ps_xstat);
	knote_processexit(pr);

	PROCTREE_LOCK();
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
	PSFLAG_CLR(pr, PS_TRACED);

	/* give children to init */
	for (qr = LIST_FIRST(&pr->ps_children); qr; qr = nqr) {
		nqr = LIST_NEXT(qr, ps_sibling);
		LIST_REMOVE(qr, ps_sibling);
		qr->ps_pptr = initprocess;
		LIST_INSERT_HEAD(&initprocess->ps_children, qr, ps_sibling);
		if (qr->ps_flags & PS_ZOMBIE)
			wakeup(initprocess);
	}

	/*
	 * A zombie from here on: wait4 may find it once proctree_mtx goes.
	 * It frees the process only when every thread is off its CPU and
	 * freed (the threads' holds), so we may still run on it.
	 */
	LIST_REMOVE(pr, ps_list);
	LIST_INSERT_HEAD(&zombprocess, pr, ps_list);
	mtx_enter(&pr->ps_mtx);
	PSFLAG_SET(pr, PS_ZOMBIE);
	pr->ps_siglist = 0;
	mtx_leave(&pr->ps_mtx);

	if (pr->ps_flags & PS_PPWAIT) {
		PSFLAG_CLR(pr, PS_PPWAIT);	/* vfork parent resumes */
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
	prsignal(pr->ps_pptr, SIGCHLD);
	wakeup(pr->ps_pptr);
	PROCTREE_UNLOCK();
}

void
exit1(struct proc *p, int xstat, int flags)
{
	struct process *pr = p->p_p;

	PFLAG_SET(p, P_WEXIT);
	mtx_enter(&pr->ps_mtx);
	p->p_sigmask = ~0U;
	mtx_leave(&pr->ps_mtx);
	if (!P_HASSIBLING(p))
		flags = EXIT_NORMAL;
	else if (flags == EXIT_NORMAL && single_thread_set(p, SINGLE_EXIT))
		flags = EXIT_THREAD;	/* another thread is exiting or execing */

	/*
	 * Let go of the address space before we are counted out: from then
	 * on the last thread may free it, and so may an execve() by another
	 * thread, long before the main thread wakes up from "thrdeath".
	 */
	p->p_vmspace = NULL;
	cpu_user_detach();

	PROCTREE_LOCK();	/* PPWAIT's wakeup goes to the parent */
	mtx_enter(&pr->ps_mtx);
	if (flags == EXIT_NORMAL && !(pr->ps_flags & PS_EXITING)) {
		PSFLAG_SET(pr, PS_EXITING);
		pr->ps_xstat = xstat;
		if (pr->ps_flags & PS_PPWAIT) {
			PSFLAG_CLR(pr, PS_PPWAIT);
			wakeup(pr->ps_pptr);
		}
	}
	TAILQ_REMOVE(&pr->ps_threads, p, p_thr_link);
	pr->ps_threadcnt--;
	p->p_siglist = 0;
	if ((p->p_flag & P_THREAD) && pr->ps_threadcnt == 0)
		wakeup(&pr->ps_threads);	/* the main thread waits for it */
	mtx_leave(&pr->ps_mtx);
	LIST_REMOVE(p, p_list);
	PROCTREE_UNLOCK();
	wakeup(&pr->ps_single);		/* single_thread_set counts us out */

	if (p->p_flag & P_THREAD)
		thread_die(p);

	/* main thread: it has the pid and the rest, so it goes last */
	mtx_enter(&pr->ps_mtx);
	while (pr->ps_threadcnt > 0)
		msleep(&pr->ps_threads, &pr->ps_mtx, 0, "thrdeath", 0);
	if (!(pr->ps_flags & PS_EXITING)) {
		PSFLAG_SET(pr, PS_EXITING);
		pr->ps_xstat = xstat;
	}
	p->p_vmspace = pr->ps_vmspace;	/* today's, not the one we had */
	mtx_leave(&pr->ps_mtx);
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

	mtx_enter(&pr->ps_mtx);
	if (pr->ps_single != NULL && pr->ps_single != p) {
		mtx_leave(&pr->ps_mtx);
		return EINTR;
	}
	pr->ps_single = p;
	PSFLAG_CLR(pr, PS_SINGLEEXIT | PS_SINGLEUNWIND);
	PSFLAG_SET(pr, mode == SINGLE_EXIT ? PS_SINGLEEXIT : PS_SINGLEUNWIND);
	for (;;) {
		busy = 0;
		spin_lock(&sched_lock);
		TAILQ_FOREACH(q, &pr->ps_threads, p_thr_link) {
			if (q == p)
				continue;
			if (q->p_flag & P_SUSPSINGLE) {
				if (mode != SINGLE_EXIT)
					continue;	/* parked */
				PFLAG_CLR(q, P_SUSPSINGLE);
				setrunnable_locked(q);
			}
			busy++;
			single_kick(q);
		}
		spin_unlock(&sched_lock);
		if (busy == 0) {
			mtx_leave(&pr->ps_mtx);
			return 0;
		}
		/* parking and exiting threads wake us; recheck now and then */
		msleep(&pr->ps_single, &pr->ps_mtx, 0, "single", hz / 10);
	}
}

void
single_thread_clear(struct proc *p)
{
	struct process *pr = p->p_p;
	struct proc *q;

	mtx_enter(&pr->ps_mtx);
	KASSERT(pr->ps_single == p);
	pr->ps_single = NULL;
	PSFLAG_CLR(pr, PS_SINGLEEXIT | PS_SINGLEUNWIND);
	spin_lock(&sched_lock);
	TAILQ_FOREACH(q, &pr->ps_threads, p_thr_link)
		if (q != p && (q->p_flag & P_SUSPSINGLE)) {
			PFLAG_CLR(q, P_SUSPSINGLE);
			setrunnable_locked(q);
		}
	spin_unlock(&sched_lock);
	mtx_leave(&pr->ps_mtx);
}

/*
 * Another thread is single-threading us.  Deep in the kernel (an
 * interruptible sleep) that means unwinding with EINTR; at the kernel
 * boundary (userret, no lock held) it means exiting or parking.
 */
int
single_thread_check(struct proc *p, int deep)
{
	struct process *pr = p->p_p;

	while (pr->ps_single != NULL && pr->ps_single != p) {
		if (deep)
			return EINTR;
		if (pr->ps_flags & PS_SINGLEEXIT)
			exit1(p, 0, EXIT_THREAD);
		/* park until single_thread_clear or a switch to EXIT */
		mtx_enter(&pr->ps_mtx);
		PFLAG_SET(p, P_SUSPSINGLE);
		wakeup(&pr->ps_single);
		spin_lock(&sched_lock);
		mtx_leave(&pr->ps_mtx);	/* sched_lock keeps clear's wakeup out */
		if (p->p_flag & P_SUSPSINGLE) {
			p->p_stat = SSTOP;
			mi_switch();
			spin_unlock(&sched_lock);
		} else
			spin_unlock(&sched_lock);
	}
	return 0;
}

/* ---------------- wait ---------------- */

/* Out of every list (proctree_mtx held); process_zap_free finishes it. */
void
process_zap_unlink(struct process *pr)
{
	PROCTREE_ASSERT();
	leavepgrp(pr);
	LIST_REMOVE(pr, ps_list);
	LIST_REMOVE(pr, ps_sibling);
	pr->ps_pptr = NULL;	/* tells a racing wait4 it is taken */
	nprocs--;
}

static int
process_unheld(const void *arg)
{
	const struct process *pr = arg;

	return __atomic_load_n(&pr->ps_holdcnt, __ATOMIC_ACQUIRE) == 0;
}

/* Free a zombie no list points at, once nothing holds it any more. */
void
process_zap_free(struct process *pr)
{
	while (!process_unheld(pr))
		tsleep_unless(&pr->ps_holdcnt, 0, "zaphold", hz / 100,
		    process_unheld, pr);
	crfree(pr->ps_ucred);
	if (pr->ps_sigacts != process0.ps_sigacts)
		free(pr->ps_sigacts, M_DEVBUF, sizeof(struct sigacts));
	process_free(pr);
}

static void
ticks2tv(uint64_t t, struct timeval *tv)
{
	tv->tv_sec = t / hz;
	tv->tv_usec = (t % hz) * (1000000 / hz);
}

static int
wait_matches(struct process *qr, struct process *pr, pid_t pid)
{
	return pid == WAIT_ANY || pr->ps_pid == pid ||
	    (pid == 0 && pr->ps_pgrp == qr->ps_pgrp) ||
	    (pid < 0 && pr->ps_pgrp != NULL && pr->ps_pgrp->pg_id == -pid);
}

/*
 * The children are scanned under proctree_mtx, which is also the sleep's
 * interlock: exit and stop wake the parent under it, so no wakeup falls
 * between the scan and the sleep.  A zombie is held across the copyouts
 * and unlinked only after they worked (another thread of the process may
 * have reaped it meanwhile: then scan again).
 */
int
sys_wait4(struct proc *q, uint64_t *args, register_t *retval)
{
	pid_t pid = (pid_t)args[0];
	int *ustatus = (int *)args[1];
	int options = (int)args[2];
	struct rusage *uru = (struct rusage *)args[3];
	struct process *qr = q->p_p, *pr;
	int nfound, err, st;

	if (options & ~(WUNTRACED | WNOHANG | WCONTINUED))
		return EINVAL;
	PROCTREE_LOCK();
	for (;;) {
		nfound = 0;
		LIST_FOREACH(pr, &qr->ps_children, ps_sibling) {
			if (!wait_matches(qr, pr, pid))
				continue;
			nfound++;
			if (pr->ps_flags & PS_ZOMBIE) {
				pid_t rpid = pr->ps_pid;
				struct ownusage own = own_usage(pr);
				struct rusage ru;

				st = pr->ps_xstat;
				memset(&ru, 0, sizeof(ru));
				ticks2tv(own.uticks, &ru.ru_utime);
				ticks2tv(own.sticks, &ru.ru_stime);
				rucnt_fill(&own.ru, &ru);
				process_hold(pr);
				PROCTREE_UNLOCK();
				err = 0;
				if (ustatus)
					err = copyout(&st, ustatus, sizeof(int));
				if (err == 0 && uru)
					err = copyout(&ru, uru, sizeof(ru));
				PROCTREE_LOCK();
				if (err) {
					PROCTREE_UNLOCK();
					process_rele(pr);
					return err;
				}
				if (pr->ps_pptr != qr) {
					PROCTREE_UNLOCK();
					process_rele(pr);
					PROCTREE_LOCK();
					break;		/* someone else got it */
				}
				child_usage(qr, pr, &own);
				process_zap_unlink(pr);
				PROCTREE_UNLOCK();
				process_rele(pr);
				process_zap_free(pr);
				retval[0] = rpid;
				return 0;
			}
			/* a tracer sees its tracee's stops without asking */
			if ((pr->ps_flags & PS_STOPPED) &&
			    !(pr->ps_flags & PS_WAITED) &&
			    ((options & WUNTRACED) ||
			    (pr->ps_flags & PS_TRACED))) {
				st = W_STOPCODE(pr->ps_xstat);
				PSFLAG_SET(pr, PS_WAITED);
				retval[0] = pr->ps_pid;
				PROCTREE_UNLOCK();
				if (ustatus)
					return copyout(&st, ustatus, sizeof(st));
				return 0;
			}
			if ((options & WCONTINUED) &&
			    (pr->ps_flags & PS_CONTINUED)) {
				st = _WCONTINUED;
				PSFLAG_CLR(pr, PS_CONTINUED);
				retval[0] = pr->ps_pid;
				PROCTREE_UNLOCK();
				if (ustatus)
					return copyout(&st, ustatus, sizeof(st));
				return 0;
			}
		}
		if (pr != NULL)
			continue;		/* broke out: scan again */
		if (nfound == 0) {
			PROCTREE_UNLOCK();
			return ECHILD;
		}
		if (options & WNOHANG) {
			PROCTREE_UNLOCK();
			retval[0] = 0;
			return 0;
		}
		if ((err = msleep(qr, &proctree_mtx, PCATCH, "wait", 0)) != 0) {
			PROCTREE_UNLOCK();
			return err;
		}
	}
}

/* ---------------- reaper ---------------- */

/*
 * Reap zombies whose parent is the kernel (kernel threads).  One still
 * held (its thread is not freed yet) waits for the next round.
 */
void
proc_reap(void)
{
	struct process *pr, *npr;
	LIST_HEAD(, process) gone = LIST_HEAD_INITIALIZER(gone);

	PROCTREE_LOCK();
	for (pr = LIST_FIRST(&process0.ps_children); pr; pr = npr) {
		npr = LIST_NEXT(pr, ps_sibling);
		if ((pr->ps_flags & PS_ZOMBIE) && pr->ps_holdcnt == 0) {
			process_zap_unlink(pr);
			LIST_INSERT_HEAD(&gone, pr, ps_list);
		}
	}
	PROCTREE_UNLOCK();
	while ((pr = LIST_FIRST(&gone)) != NULL) {
		LIST_REMOVE(pr, ps_list);
		process_zap_free(pr);
	}
}

/* sched_lock held, as thread_die has it when it queues itself */
static int
reaper_work(const void *arg)
{
	return !TAILQ_EMPTY(&deadproc);
}

/*
 * Free dead threads.  Taking sched_lock guarantees each one has
 * finished switching away (it held sched_lock across its last switch).
 * Each thread held its process (process_addthread); that hold goes now.
 */
static void
reaper(void *arg)
{
	struct threadlist list;
	struct process *pr;
	struct proc *p;

	for (;;) {
		TAILQ_INIT(&list);
		spin_lock(&sched_lock);
		TAILQ_CONCAT(&list, &deadproc, p_runq);
		spin_unlock(&sched_lock);
		while ((p = TAILQ_FIRST(&list)) != NULL) {
			TAILQ_REMOVE(&list, p, p_runq);
			pr = p->p_p;
			if (p->p_ucred)
				crfree(p->p_ucred);
			thread_free(p);
			if (pr != NULL)
				process_rele(pr);
		}
		proc_reap();
		/*
		 * Not a plain tsleep: wait4 waits for the hold dropped above,
		 * so a death missed on the way to sleep stalled the parent
		 * for the whole timeout.
		 */
		tsleep_unless(&deadproc, 0, "reaper", hz, reaper_work, NULL);
	}
}

void
reaper_start(void)
{
	kthread_create(reaper, NULL, "reaper");
}
