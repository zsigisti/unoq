/* fork(), vfork(), __tfork() and kernel threads. */
#include <sys/systm.h>
#include <sys/malloc.h>
#include <sys/proc.h>
#include <sys/uio.h>
#include <sys/ktrace.h>
#include <sys/file.h>
#include <sys/filedesc.h>
#include <sys/vnode.h>
#include <sys/lock.h>
#include <sys/unistd.h>
#include <machine/cpu.h>
#include <uvm/uvm_extern.h>

int	sys_fork(struct proc *, uint64_t *, register_t *);
int	sys_vfork(struct proc *, uint64_t *, register_t *);
int	sys___tfork(struct proc *, uint64_t *, register_t *);


/*
 * kern.forkstat, struct forkstat: fork, vfork, __tfork, kernel threads, and
 * the pages each parent had in memory at the time (kernel threads: 0).
 */
struct forkcnt forkcnt;

static void
count_fork(int kind, struct process *pr)
{
	__atomic_fetch_add(&forkcnt.cnt[kind], 1, __ATOMIC_RELAXED);
	__atomic_fetch_add(&forkcnt.siz[kind],
	    pr->ps_vmspace->vm_pmap->pm_resident, __ATOMIC_RELAXED);
}

/* First code a forked user thread runs (on its own kernel stack). */
static void
child_return(void *arg)
{
	struct proc *p = curproc;
	(void)arg;
	p->p_tf->tf_x[0] = 0;
	p->p_tf->tf_spsr &= ~PSR_C;
	userret(p->p_tf);
}

/* sched_lock not held */
static void
thread_start(struct proc *p)
{
	sched_fork(curproc, p);
	spin_lock(&sched_lock);
	sched_add(p);
	spin_unlock(&sched_lock);
}

/*
 * New process with one thread, a copy of the calling thread p1.  Other
 * threads of p1's process are not copied (POSIX fork in a threaded
 * process).
 */
int
fork1(struct proc *p1, int flags, pid_t *pidp)
{
	struct process *pr1 = p1->p_p, *pr2;
	struct proc *p2;

	if (nprocs >= 1000)
		return EAGAIN;
	if ((p2 = thread_alloc()) == NULL)
		return ENOMEM;
	pr2 = process_alloc();

	pr2->ps_flags = pr1->ps_flags & (PS_CONTROLT | PS_SUGID | PS_LINUX |
	    PS_PLEDGE | PS_EXECPLEDGE | PS_WXNEEDED);
	pr2->ps_pledge = pr1->ps_pledge;
	pr2->ps_execpledge = pr1->ps_execpledge;
	unveil_copy(pr1, pr2);
	pr2->ps_kbind_addr = pr1->ps_kbind_addr;	/* same ld.so, same place */
	pr2->ps_kbind_cookie = pr1->ps_kbind_cookie;
	pr2->ps_sigacts = malloc(sizeof(struct sigacts), M_DEVBUF, M_WAITOK);
	mtx_enter(&pr1->ps_mtx);	/* setuid, sigaction of other threads */
	pr2->ps_ucred = pr1->ps_ucred;
	crhold(pr2->ps_ucred);
	*pr2->ps_sigacts = *pr1->ps_sigacts;
	mtx_leave(&pr1->ps_mtx);
	pr2->ps_umask = pr1->ps_umask;
	memcpy(pr2->ps_rlimit, pr1->ps_rlimit, sizeof(pr2->ps_rlimit));
	memcpy(pr2->ps_comm, pr1->ps_comm, sizeof(pr2->ps_comm));
	memcpy(pr2->ps_execpath, pr1->ps_execpath, sizeof(pr2->ps_execpath));
	memcpy(pr2->ps_args, pr1->ps_args, sizeof(pr2->ps_args));
	pr2->ps_argslen = pr1->ps_argslen;
	pr2->ps_argc = pr1->ps_argc;
	pr2->ps_sigcode = pr1->ps_sigcode;
	pr2->ps_nice = pr1->ps_nice;
	pr2->ps_rtableid = pr1->ps_rtableid;	/* route(8) -T, setrtable(2) */
	pr2->ps_start.tv_sec = nsecuptime() / 1000000000ULL;

	pr2->ps_fd = fdcopy(pr1->ps_fd);
	pr2->ps_cwd = pr1->ps_cwd;
	if (pr2->ps_cwd)
		vref(pr2->ps_cwd);
	pr2->ps_root = pr1->ps_root;
	if (pr2->ps_root)
		vref(pr2->ps_root);
	pr2->ps_textvp = pr1->ps_textvp;
	if (pr2->ps_textvp)
		vref(pr2->ps_textvp);
	pr2->ps_vmspace = uvmspace_fork(pr1->ps_vmspace);

	process_addthread(pr2, p2);
	p2->p_stat = SIDL;
	p2->p_sigmask = p1->p_sigmask;
	p2->p_sigstk = p1->p_sigstk;
	/* the live register: Linux binaries set it without __set_tcb */
	p2->p_tcb = p1 == curproc ? READ_SPECIALREG(tpidr_el0) : p1->p_tcb;
	memcpy(p2->p_name, p1->p_name, sizeof(p2->p_name));
	cpu_fork(p1, p2, child_return, NULL);

	if (flags & FORK_VFORK)
		PSFLAG_SET(pr2, PS_PPWAIT);

	/* visible from here on: kill, ps, the pagedaemon find it */
	PROCTREE_LOCK();
	pr2->ps_pid = pid_alloc();
	pr2->ps_pptr = pr1;
	LIST_INSERT_HEAD(&pr1->ps_children, pr2, ps_sibling);
	pr2->ps_pgrp = pr1->ps_pgrp;
	LIST_INSERT_HEAD(&pr1->ps_pgrp->pg_members, pr2, ps_pglist);
	LIST_INSERT_HEAD(&allprocess, pr2, ps_list);
	nprocs++;
	if (flags & FORK_VFORK)
		process_hold(pr2);	/* we sleep on it below */
	PROCTREE_UNLOCK();

	if (pidp)
		*pidp = pr2->ps_pid;
	knote_processfork(pr1, pr2->ps_pid);	/* EVFILT_PROC NOTE_FORK */
	if (pr1->ps_traceflag & KTRFAC_INHERIT) {	/* ktrace -i */
		rw_enter_write(&ktrace_rwl);
		if (pr1->ps_tracevp != NULL)	/* it may have just stopped */
			ktrsettrace(pr2, pr1->ps_traceflag, pr1->ps_tracevp,
			    pr1->ps_tracecred);
		rw_exit_write(&ktrace_rwl);
	}
	count_fork(flags & FORK_VFORK ? 1 : 0, pr1);
	thread_start(p2);

	/* vfork: parent waits until the child execs or exits */
	if (flags & FORK_VFORK) {
		/* exec and exit clear PS_PPWAIT and wake us under proctree_mtx */
		PROCTREE_LOCK();
		while (pr2->ps_flags & PS_PPWAIT)
			msleep(pr1, &proctree_mtx, 0, "ppwait", 0);
		PROCTREE_UNLOCK();
		process_rele(pr2);
	}
	return 0;
}

int
sys_fork(struct proc *p, uint64_t *args, register_t *retval)
{
	pid_t pid;
	int err = fork1(p, 0, &pid);

	if (err == 0)
		retval[0] = pid;
	return err;
}

int
sys_vfork(struct proc *p, uint64_t *args, register_t *retval)
{
	pid_t pid;
	int err = fork1(p, FORK_VFORK, &pid);

	if (err == 0)
		retval[0] = pid;
	return err;
}

/*
 * __tfork(param, psize): a new thread in the caller's process, starting
 * with a copy of the caller's registers, on param->tf_stack with
 * tpidr_el0 = param->tf_tcb.  The new tid is stored at param->tf_tid
 * before either thread returns.
 */
int
sys___tfork(struct proc *p, uint64_t *args, register_t *retval)
{
	struct process *pr = p->p_p;
	struct __tfork param;
	size_t psize = (size_t)args[1];
	struct proc *np;
	pid_t tid;
	int err;

	if (psize == 0 || psize > sizeof(param))
		return EINVAL;
	memset(&param, 0, sizeof(param));
	if ((err = copyin((void *)args[0], &param, psize)) != 0)
		return err;
	if (pr->ps_flags & (PS_EXITING | PS_SINGLEEXIT | PS_SINGLEUNWIND))
		return EINTR;
	if (pr->ps_threadcnt >= 512)
		return EAGAIN;
	if ((np = thread_alloc()) == NULL)
		return ENOMEM;

	process_addthread(pr, np);
	np->p_stat = SIDL;
	np->p_sigmask = p->p_sigmask;
	np->p_tcb = (uint64_t)param.tf_tcb;
	cpu_fork(p, np, child_return, NULL);
	np->p_tf->tf_sp = (uint64_t)param.tf_stack & ~15ULL;
	tid = np->p_tid;

	if (param.tf_tid != NULL &&
	    (err = copyout(&tid, param.tf_tid, sizeof(tid))) != 0) {
		/* nobody can learn about the thread: undo it */
		process_removethread(pr, np);
		crfree(np->p_ucred);
		thread_free(np);
		process_rele(pr);
		return err;
	}
	count_fork(2, pr);
	thread_start(np);
	retval[0] = tid;
	return 0;
}

struct proc *
kthread_create(void (*func)(void *), void *arg, const char *name)
{
	struct process *pr = process_alloc();
	struct proc *p = thread_alloc();

	if (p == NULL)
		panic("kthread_create");
	pr->ps_flags = PS_SYSTEM;
	pr->ps_ucred = process0.ps_ucred;
	crhold(pr->ps_ucred);
	pr->ps_sigacts = process0.ps_sigacts;
	memcpy(pr->ps_rlimit, process0.ps_rlimit, sizeof(pr->ps_rlimit));
	strlcpy(pr->ps_comm, name, sizeof(pr->ps_comm));
	process_addthread(pr, p);
	PFLAG_SET(p, P_SYSTEM);
	cpu_fork(NULL, p, func, arg);
	PROCTREE_LOCK();
	pr->ps_pid = pid_alloc();
	pr->ps_pptr = &process0;
	LIST_INSERT_HEAD(&process0.ps_children, pr, ps_sibling);
	LIST_INSERT_HEAD(&allprocess, pr, ps_list);
	nprocs++;
	PROCTREE_UNLOCK();
	__atomic_fetch_add(&forkcnt.cnt[3], 1, __ATOMIC_RELAXED);
	thread_start(p);
	return p;
}
