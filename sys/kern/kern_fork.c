/* fork(), vfork() and kernel threads. */
#include <sys/systm.h>
#include <sys/malloc.h>
#include <sys/proc.h>
#include <sys/file.h>
#include <sys/filedesc.h>
#include <sys/vnode.h>
#include <sys/lock.h>
#include <machine/cpu.h>
#include <uvm/uvm_extern.h>

int	sys_fork(struct proc *, uint64_t *, register_t *);
int	sys_vfork(struct proc *, uint64_t *, register_t *);

/* First code a forked user child runs (on its own kernel stack). */
static void
child_return(void *arg)
{
	struct proc *p = curproc;
	(void)arg;
	KERNEL_LOCK();
	p->p_tf->tf_x[0] = 0;
	p->p_tf->tf_spsr &= ~PSR_C;
	KERNEL_UNLOCK();
	userret(p->p_tf);
}

int
fork1(struct proc *p1, int flags, struct proc **rp)
{
	struct proc *p2;

	if (nprocs >= 1000)
		return EAGAIN;
	if ((p2 = proc_alloc()) == NULL)
		return ENOMEM;

	p2->p_pid = pid_alloc();
	p2->p_stat = SIDL;
	p2->p_pptr = p1;
	p2->p_flag = 0;
	p2->p_ucred = p1->p_ucred;
	crhold(p2->p_ucred);
	p2->p_umask = p1->p_umask;
	p2->p_sigmask = p1->p_sigmask;
	p2->p_sigacts = malloc(sizeof(struct sigacts), M_DEVBUF, M_WAITOK);
	*p2->p_sigacts = *p1->p_sigacts;
	memcpy(p2->p_rlimit, p1->p_rlimit, sizeof(p2->p_rlimit));
	memcpy(p2->p_comm, p1->p_comm, sizeof(p2->p_comm));
	memcpy(p2->p_execpath, p1->p_execpath, sizeof(p2->p_execpath));
	memcpy(p2->p_args, p1->p_args, sizeof(p2->p_args));
	p2->p_argslen = p1->p_argslen;
	p2->p_argc = p1->p_argc;
	p2->p_sigcode = p1->p_sigcode;
	p2->p_tcb = p1->p_tcb;
	p2->p_nice = p1->p_nice;
	if (p1->p_flag & P_CONTROLT)
		p2->p_flag |= P_CONTROLT;
	p2->p_start.tv_sec = nsecuptime() / 1000000000ULL;

	p2->p_fd = fdcopy(p1->p_fd);
	p2->p_cwd = p1->p_cwd;
	if (p2->p_cwd)
		vref(p2->p_cwd);
	p2->p_root = p1->p_root;
	if (p2->p_root)
		vref(p2->p_root);
	p2->p_textvp = p1->p_textvp;
	if (p2->p_textvp)
		vref(p2->p_textvp);

	p2->p_vmspace = uvmspace_fork(p1->p_vmspace);
	cpu_fork(p1, p2, child_return, NULL);

	LIST_INSERT_HEAD(&p1->p_children, p2, p_sibling);
	p2->p_pgrp = p1->p_pgrp;
	LIST_INSERT_HEAD(&p1->p_pgrp->pg_members, p2, p_pglist);
	LIST_INSERT_HEAD(&allproc, p2, p_list);
	nprocs++;

	if (flags & FORK_VFORK)
		p1->p_flag |= P_PPWAIT;

	spin_lock(&sched_lock);
	sched_add(p2);
	spin_unlock(&sched_lock);

	/* vfork: parent waits until the child execs or exits */
	if (flags & FORK_VFORK)
		while (p1->p_flag & P_PPWAIT)
			tsleep(p1, 0, "ppwait", 0);
	if (rp)
		*rp = p2;
	return 0;
}

int
sys_fork(struct proc *p, uint64_t *args, register_t *retval)
{
	struct proc *c;
	int err = fork1(p, 0, &c);

	if (err == 0)
		retval[0] = c->p_pid;
	return err;
}

int
sys_vfork(struct proc *p, uint64_t *args, register_t *retval)
{
	struct proc *c;
	int err = fork1(p, FORK_VFORK, &c);

	if (err == 0)
		retval[0] = c->p_pid;
	return err;
}

struct proc *
kthread_create(void (*func)(void *), void *arg, const char *name)
{
	struct proc *p = proc_alloc();

	if (p == NULL)
		panic("kthread_create");
	p->p_pid = pid_alloc();
	p->p_flag = P_SYSTEM;
	p->p_ucred = proc0.p_ucred;
	crhold(p->p_ucred);
	p->p_sigacts = proc0.p_sigacts;
	p->p_pptr = &proc0;
	LIST_INSERT_HEAD(&proc0.p_children, p, p_sibling);
	strlcpy(p->p_comm, name, sizeof(p->p_comm));
	cpu_fork(NULL, p, func, arg);
	LIST_INSERT_HEAD(&allproc, p, p_list);
	nprocs++;
	spin_lock(&sched_lock);
	sched_add(p);
	spin_unlock(&sched_lock);
	return p;
}
