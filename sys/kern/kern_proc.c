/* Process table, pids, process groups, sessions, credentials. */
#include <sys/systm.h>
#include <sys/malloc.h>
#include <sys/proc.h>
#include <sys/lock.h>
#include <sys/tty.h>
#include <machine/cpu.h>
#include <uvm/uvm_extern.h>

struct processlist allprocess = LIST_HEAD_INITIALIZER(allprocess);
struct processlist zombprocess = LIST_HEAD_INITIALIZER(zombprocess);
struct proclist	allthreads = LIST_HEAD_INITIALIZER(allthreads);
static LIST_HEAD(, pgrp) pgrphash = LIST_HEAD_INITIALIZER(pgrphash);
struct process	*initprocess;
int		 nprocs;
static pid_t	 lastpid, lasttid;

struct process *
prfind(pid_t pid)
{
	struct process *pr;

	LIST_FOREACH(pr, &allprocess, ps_list)
		if (pr->ps_pid == pid)
			return pr;
	return NULL;
}

static struct process *
zombiefind(pid_t pid)
{
	struct process *pr;

	LIST_FOREACH(pr, &zombprocess, ps_list)
		if (pr->ps_pid == pid)
			return pr;
	return NULL;
}

/* Live thread by user-visible id. */
struct proc *
tfind(pid_t tid)
{
	struct proc *p;

	LIST_FOREACH(p, &allthreads, p_list)
		if (p->p_tid == tid)
			return p;
	return NULL;
}

struct pgrp *
pgfind(pid_t pgid)
{
	struct pgrp *pg;

	LIST_FOREACH(pg, &pgrphash, pg_hash)
		if (pg->pg_id == pgid)
			return pg;
	return NULL;
}

pid_t
pid_alloc(void)
{
	for (;;) {
		if (++lastpid > PID_MAX)
			lastpid = 2;
		if (!prfind(lastpid) && !zombiefind(lastpid) &&
		    !pgfind(lastpid))
			return lastpid;
	}
}

/* Thread ids live above the pid range, as OpenBSD's do. */
pid_t
tid_alloc(void)
{
	for (;;) {
		if (++lasttid >= THREAD_PID_OFFSET)
			lasttid = 1;
		if (!tfind(THREAD_PID_OFFSET + lasttid))
			return THREAD_PID_OFFSET + lasttid;
	}
}

struct process *
process_alloc(void)
{
	struct process *pr = malloc(sizeof(*pr), M_DEVBUF, M_WAITOK | M_ZERO);

	LIST_INIT(&pr->ps_children);
	LIST_INIT(&pr->ps_sigio);
	TAILQ_INIT(&pr->ps_threads);
	mtx_init(&pr->ps_mtx, IPL_HIGH);
	klist_init_mutex(&pr->ps_klist, &pr->ps_mtx);	/* EVFILT_PROC */
	return pr;
}

void
process_free(struct process *pr)
{
	free(pr, M_DEVBUF, sizeof(*pr));
}

struct proc *
thread_alloc(void)
{
	struct proc *p = malloc(sizeof(*p), M_DEVBUF, M_WAITOK | M_ZERO);

	p->p_kstack = kstack_alloc();
	if (p->p_kstack == 0) {
		free(p, M_DEVBUF, sizeof(*p));
		return NULL;
	}
	p->p_sigstk.ss_flags = SS_DISABLE;
	return p;
}

void
thread_free(struct proc *p)
{
	kstack_free(p->p_kstack);
	free(p, M_DEVBUF, sizeof(*p));
}

/* Make p a live thread of pr: tid, thread list, cached pointers. */
void
process_addthread(struct process *pr, struct proc *p)
{
	p->p_p = pr;
	p->p_tid = tid_alloc();
	p->p_vmspace = pr->ps_vmspace;
	p->p_fd = pr->ps_fd;
	p->p_ucred = pr->ps_ucred;
	if (p->p_ucred)
		crhold(p->p_ucred);
	if (pr->ps_mainproc == NULL)
		pr->ps_mainproc = p;
	else
		p->p_flag |= P_THREAD;
	TAILQ_INSERT_TAIL(&pr->ps_threads, p, p_thr_link);
	pr->ps_threadcnt++;
	LIST_INSERT_HEAD(&allthreads, p, p_list);
}

/* ---- credentials ---- */

struct ucred *
crget(void)
{
	struct ucred *cr = malloc(sizeof(*cr), M_DEVBUF, M_WAITOK | M_ZERO);
	cr->cr_ref = 1;
	return cr;
}

void
crhold(struct ucred *cr)
{
	cr->cr_ref++;
}

void
crfree(struct ucred *cr)
{
	if (--cr->cr_ref == 0)
		free(cr, M_DEVBUF, sizeof(*cr));
}

struct ucred *
crdup(struct ucred *cr)
{
	struct ucred *n = crget();
	*n = *cr;
	n->cr_ref = 1;
	return n;
}

/*
 * Change the process's credentials from thread p.  The other threads
 * pick the new ones up at their next system call (refreshcreds), as
 * OpenBSD's do.
 */
void
proc_setcred(struct proc *p, struct ucred *cr)
{
	struct process *pr = p->p_p;
	struct ucred *old = pr->ps_ucred;

	pr->ps_ucred = cr;	/* the caller's reference moves here */
	if (old)
		crfree(old);
	refreshcreds(p);
}

void
refreshcreds(struct proc *p)
{
	struct ucred *cr = p->p_p->ps_ucred;

	if (p->p_ucred == cr)
		return;
	crhold(cr);
	if (p->p_ucred)
		crfree(p->p_ucred);
	p->p_ucred = cr;
}

int
suser(struct proc *p)
{
	return p->p_ucred->cr_uid == 0 ? 0 : EPERM;
}

/* ---- process groups and sessions ---- */

static void
pgdelete(struct pgrp *pg)
{
	sigio_dispose(&pg->pg_sigiolist);	/* SIGIO registrations die with it */
	if (pg->pg_session->s_ttyp && pg->pg_session->s_ttyp->t_pgrp == pg)
		pg->pg_session->s_ttyp->t_pgrp = NULL;
	LIST_REMOVE(pg, pg_hash);
	if (--pg->pg_session->s_count == 0) {
		struct session *s = pg->pg_session;
		if (s->s_ttyp && s->s_ttyp->t_session == s)
			s->s_ttyp->t_session = NULL;
		free(s, M_DEVBUF, sizeof(*s));
	}
	free(pg, M_DEVBUF, sizeof(*pg));
}

static int
process_stopped(struct process *pr)
{
	return (pr->ps_flags & PS_STOPPED) != 0;
}

/*
 * Job control accounting (adapted from 4.4BSD): a process group is
 * "orphaned" when no member has a parent in a different group of the
 * same session.  Orphaned groups with stopped members get SIGHUP+SIGCONT.
 */
static void
orphanpg(struct pgrp *pg)
{
	struct process *pr;

	LIST_FOREACH(pr, &pg->pg_members, ps_pglist) {
		if (process_stopped(pr)) {
			LIST_FOREACH(pr, &pg->pg_members, ps_pglist) {
				prsignal(pr, SIGHUP);
				prsignal(pr, SIGCONT);
			}
			return;
		}
	}
}

void
fixjobc(struct process *pr, struct pgrp *pg, int entering)
{
	struct pgrp *hispg;
	struct session *mysess = pg->pg_session;
	struct process *qr;

	if (pr->ps_pptr && (hispg = pr->ps_pptr->ps_pgrp) != pg &&
	    hispg && hispg->pg_session == mysess) {
		if (entering)
			pg->pg_jobc++;
		else if (--pg->pg_jobc == 0)
			orphanpg(pg);
	}
	LIST_FOREACH(qr, &pr->ps_children, ps_sibling) {
		if ((hispg = qr->ps_pgrp) != pg && hispg &&
		    hispg->pg_session == mysess &&
		    !(qr->ps_flags & PS_ZOMBIE)) {
			if (entering)
				hispg->pg_jobc++;
			else if (--hispg->pg_jobc == 0)
				orphanpg(hispg);
		}
	}
}

int
enterpgrp(struct process *pr, pid_t pgid, int mksess)
{
	struct pgrp *pg = pgfind(pgid);

	if (pg == NULL) {
		pg = malloc(sizeof(*pg), M_DEVBUF, M_WAITOK | M_ZERO);
		LIST_INIT(&pg->pg_members);
		LIST_INIT(&pg->pg_sigiolist);
		pg->pg_id = pgid;
		if (mksess) {
			struct session *s = malloc(sizeof(*s), M_DEVBUF,
			    M_WAITOK | M_ZERO);
			s->s_leader = pr;
			s->s_sid = pr->ps_pid;
			s->s_count = 1;
			if (pr->ps_pgrp)
				memcpy(s->s_login,
				    pr->ps_pgrp->pg_session->s_login,
				    sizeof(s->s_login));
			pg->pg_session = s;
			pr->ps_flags &= ~PS_CONTROLT;
		} else {
			pg->pg_session = pr->ps_pgrp->pg_session;
			pg->pg_session->s_count++;
		}
		LIST_INSERT_HEAD(&pgrphash, pg, pg_hash);
	} else if (pg == pr->ps_pgrp)
		return 0;

	if (pr->ps_pgrp) {
		fixjobc(pr, pg, 1);
		fixjobc(pr, pr->ps_pgrp, 0);
		LIST_REMOVE(pr, ps_pglist);
		if (LIST_EMPTY(&pr->ps_pgrp->pg_members))
			pgdelete(pr->ps_pgrp);
	}
	pr->ps_pgrp = pg;
	LIST_INSERT_HEAD(&pg->pg_members, pr, ps_pglist);
	return 0;
}

void
leavepgrp(struct process *pr)
{
	struct pgrp *pg = pr->ps_pgrp;

	if (pg == NULL)
		return;
	LIST_REMOVE(pr, ps_pglist);
	pr->ps_pgrp = NULL;
	if (LIST_EMPTY(&pg->pg_members))
		pgdelete(pg);
}

void
pgsignal(struct pgrp *pg, int sig, int checkctty)
{
	struct process *pr;

	if (pg == NULL)
		return;
	LIST_FOREACH(pr, &pg->pg_members, ps_pglist)
		if (!checkctty || (pr->ps_flags & PS_CONTROLT))
			prsignal(pr, sig);
}
