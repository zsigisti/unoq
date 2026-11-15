/* exit() and wait(). */
#include <sys/systm.h>
#include <sys/malloc.h>
#include <sys/proc.h>
#include <sys/file.h>
#include <sys/filedesc.h>
#include <sys/vnode.h>
#include <sys/wait.h>
#include <sys/resource.h>
#include <sys/lock.h>
#include <sys/tty.h>
#include <machine/cpu.h>
#include <machine/cpufunc.h>
#include <uvm/uvm_extern.h>

int
sys_exit(struct proc *p, uint64_t *args, register_t *retval)
{
	exit1(p, W_EXITCODE((int)args[0] & 0xff, 0));
}

int
sys___threxit(struct proc *p, uint64_t *args, register_t *retval)
{
	exit1(p, W_EXITCODE(0, 0));
}

void
exit1(struct proc *p, int xstat)
{
	struct proc *q, *nq;

	if (p == initproc)
		panic("init died (status %#x)", xstat);
	p->p_flag |= P_WEXIT;
	p->p_sigmask = ~0U;
	p->p_itimer.it_value.tv_sec = p->p_itimer.it_value.tv_usec = 0;
	p->p_alarm_tick = 0;

	/* session leader: hang up the terminal */
	if (p->p_pgrp && p->p_pgrp->pg_session->s_leader == p) {
		struct session *sp = p->p_pgrp->pg_session;
		if (sp->s_ttyp && sp->s_ttyp->t_session == sp) {
			if (sp->s_ttyp->t_pgrp)
				pgsignal(sp->s_ttyp->t_pgrp, SIGHUP, 1);
			sp->s_ttyp->t_pgrp = NULL;
			sp->s_ttyp->t_session = NULL;
		}
		if (sp->s_ttyvp) {
			vrele(sp->s_ttyvp);
			sp->s_ttyvp = NULL;
		}
		sp->s_leader = NULL;
	}

	fdfree(p->p_fd, p);
	p->p_fd = NULL;
	if (p->p_cwd)
		vrele(p->p_cwd);
	if (p->p_root)
		vrele(p->p_root);
	if (p->p_textvp)
		vrele(p->p_textvp);
	p->p_cwd = p->p_root = p->p_textvp = NULL;

	/* leave the address space: point TTBR0 nowhere before freeing */
	WRITE_SPECIALREG(tcr_el1, READ_SPECIALREG(tcr_el1) | (1ULL << 7));
	WRITE_SPECIALREG(ttbr0_el1, 0);
	isb();
	uvmspace_free(p->p_vmspace);
	p->p_vmspace = NULL;

	if (p->p_pgrp)
		fixjobc(p, p->p_pgrp, 0);

	/* give children to init */
	for (q = LIST_FIRST(&p->p_children); q; q = nq) {
		nq = LIST_NEXT(q, p_sibling);
		LIST_REMOVE(q, p_sibling);
		q->p_pptr = initproc;
		LIST_INSERT_HEAD(&initproc->p_children, q, p_sibling);
		if (q->p_stat == SZOMB)
			wakeup(initproc);
	}

	p->p_xstat = xstat;
	LIST_REMOVE(p, p_list);
	LIST_INSERT_HEAD(&zombproc, p, p_list);

	if (p->p_pptr->p_flag & P_PPWAIT) {
		p->p_pptr->p_flag &= ~P_PPWAIT;	/* vfork parent resumes */
		wakeup(p->p_pptr);
	}
	if (p->p_pptr->p_sigacts->ps_flags & SAS_NOCLDWAIT) {
		/* parent does not want zombies: init reaps */
		struct proc *pp = p->p_pptr;
		LIST_REMOVE(p, p_sibling);
		p->p_pptr = initproc;
		LIST_INSERT_HEAD(&initproc->p_children, p, p_sibling);
		if (LIST_EMPTY(&pp->p_children))
			wakeup(pp);
	}
	psignal(p->p_pptr, SIGCHLD);
	wakeup(p->p_pptr);

	kernel_lock_release_all();
	spin_lock(&sched_lock);
	p->p_stat = SZOMB;
	mi_switch();
	panic("zombie ran");
}

static void
proc_zap(struct proc *p)
{
	/* make sure it is fully off its CPU */
	spin_lock(&sched_lock);
	spin_unlock(&sched_lock);
	leavepgrp(p);
	LIST_REMOVE(p, p_list);
	LIST_REMOVE(p, p_sibling);
	crfree(p->p_ucred);
	if (p->p_sigacts != proc0.p_sigacts)
		free(p->p_sigacts, M_DEVBUF, sizeof(struct sigacts));
	nprocs--;
	proc_free(p);
}

int
sys_wait4(struct proc *q, uint64_t *args, register_t *retval)
{
	pid_t pid = (pid_t)args[0];
	int *ustatus = (int *)args[1];
	int options = (int)args[2];
	struct rusage *uru = (struct rusage *)args[3];
	struct proc *p;
	int nfound, err;

	if (options & ~(WUNTRACED | WNOHANG | WCONTINUED))
		return EINVAL;
	for (;;) {
		nfound = 0;
		LIST_FOREACH(p, &q->p_children, p_sibling) {
			if (pid != WAIT_ANY && p->p_pid != pid &&
			    (pid != 0 || p->p_pgrp != q->p_pgrp) &&
			    (pid >= 0 || p->p_pgrp->pg_id != -pid))
				continue;
			nfound++;
			if (p->p_stat == SZOMB) {
				retval[0] = p->p_pid;
				if (ustatus && (err = copyout(&p->p_xstat,
				    ustatus, sizeof(int))))
					return err;
				if (uru) {
					struct rusage ru;
					memset(&ru, 0, sizeof(ru));
					ru.ru_utime.tv_sec = p->p_uticks / hz;
					ru.ru_utime.tv_usec = (p->p_uticks % hz) *
					    (1000000 / hz);
					ru.ru_stime.tv_sec = p->p_sticks / hz;
					ru.ru_stime.tv_usec = (p->p_sticks % hz) *
					    (1000000 / hz);
					if ((err = copyout(&ru, uru, sizeof(ru))))
						return err;
				}
				q->p_cuticks += p->p_uticks + p->p_cuticks;
				q->p_csticks += p->p_sticks + p->p_csticks;
				proc_zap(p);
				return 0;
			}
			if (p->p_stat == SSTOP && !(p->p_flag & P_WAITED) &&
			    (options & WUNTRACED)) {
				int st = W_STOPCODE(p->p_xstat);
				p->p_flag |= P_WAITED;
				retval[0] = p->p_pid;
				if (ustatus)
					return copyout(&st, ustatus, sizeof(st));
				return 0;
			}
			if ((options & WCONTINUED) &&
			    (p->p_flag & P_CONTINUED)) {
				int st = _WCONTINUED;
				p->p_flag &= ~P_CONTINUED;
				retval[0] = p->p_pid;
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
		if ((err = tsleep(q, PCATCH, "wait", 0)) != 0)
			return err;
	}
}

/* Reap zombies whose parent is the kernel (kernel threads). */
void
proc_reap(void)
{
	struct proc *p, *np;

	for (p = LIST_FIRST(&proc0.p_children); p; p = np) {
		np = LIST_NEXT(p, p_sibling);
		if (p->p_stat == SZOMB)
			proc_zap(p);
	}
}
