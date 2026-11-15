/* Process table, pids, process groups, sessions, credentials. */
#include <sys/systm.h>
#include <sys/malloc.h>
#include <sys/proc.h>
#include <sys/lock.h>
#include <sys/tty.h>
#include <machine/cpu.h>
#include <uvm/uvm_extern.h>

struct proclist	allproc = LIST_HEAD_INITIALIZER(allproc);
struct proclist	zombproc = LIST_HEAD_INITIALIZER(zombproc);
static LIST_HEAD(, pgrp) pgrphash = LIST_HEAD_INITIALIZER(pgrphash);
struct proc	*initproc;
int		 nprocs;
static pid_t	 lastpid;

struct proc *
pfind(pid_t pid)
{
	struct proc *p;

	LIST_FOREACH(p, &allproc, p_list)
		if (p->p_pid == pid)
			return p;
	return NULL;
}

static struct proc *
zpfind(pid_t pid)
{
	struct proc *p;

	LIST_FOREACH(p, &zombproc, p_list)
		if (p->p_pid == pid)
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
		if (!pfind(lastpid) && !zpfind(lastpid) && !pgfind(lastpid))
			return lastpid;
	}
}

struct proc *
proc_alloc(void)
{
	struct proc *p = malloc(sizeof(*p), M_DEVBUF, M_WAITOK | M_ZERO);

	p->p_kstack = kstack_alloc();
	if (p->p_kstack == 0) {
		free(p, M_DEVBUF, sizeof(*p));
		return NULL;
	}
	LIST_INIT(&p->p_children);
	return p;
}

void
proc_free(struct proc *p)
{
	kstack_free(p->p_kstack);
	free(p, M_DEVBUF, sizeof(*p));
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

int
suser(struct proc *p)
{
	return p->p_ucred->cr_uid == 0 ? 0 : EPERM;
}

/* ---- process groups and sessions ---- */

static void
pgdelete(struct pgrp *pg)
{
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

/*
 * Job control accounting (adapted from 4.4BSD): a process group is
 * "orphaned" when no member has a parent in a different group of the
 * same session.  Orphaned groups with stopped members get SIGHUP+SIGCONT.
 */
static void
orphanpg(struct pgrp *pg)
{
	struct proc *p;

	LIST_FOREACH(p, &pg->pg_members, p_pglist) {
		if (p->p_stat == SSTOP) {
			LIST_FOREACH(p, &pg->pg_members, p_pglist) {
				psignal(p, SIGHUP);
				psignal(p, SIGCONT);
			}
			return;
		}
	}
}

void
fixjobc(struct proc *p, struct pgrp *pg, int entering)
{
	struct pgrp *hispg;
	struct session *mysess = pg->pg_session;
	struct proc *q;

	if (p->p_pptr && (hispg = p->p_pptr->p_pgrp) != pg &&
	    hispg && hispg->pg_session == mysess) {
		if (entering)
			pg->pg_jobc++;
		else if (--pg->pg_jobc == 0)
			orphanpg(pg);
	}
	LIST_FOREACH(q, &p->p_children, p_sibling) {
		if ((hispg = q->p_pgrp) != pg && hispg &&
		    hispg->pg_session == mysess && q->p_stat != SZOMB) {
			if (entering)
				hispg->pg_jobc++;
			else if (--hispg->pg_jobc == 0)
				orphanpg(hispg);
		}
	}
}

int
enterpgrp(struct proc *p, pid_t pgid, int mksess)
{
	struct pgrp *pg = pgfind(pgid);

	if (pg == NULL) {
		pg = malloc(sizeof(*pg), M_DEVBUF, M_WAITOK | M_ZERO);
		LIST_INIT(&pg->pg_members);
		pg->pg_id = pgid;
		if (mksess) {
			struct session *s = malloc(sizeof(*s), M_DEVBUF,
			    M_WAITOK | M_ZERO);
			s->s_leader = p;
			s->s_sid = p->p_pid;
			s->s_count = 1;
			if (p->p_pgrp)
				memcpy(s->s_login,
				    p->p_pgrp->pg_session->s_login,
				    sizeof(s->s_login));
			pg->pg_session = s;
			p->p_flag &= ~P_CONTROLT;
		} else {
			pg->pg_session = p->p_pgrp->pg_session;
			pg->pg_session->s_count++;
		}
		LIST_INSERT_HEAD(&pgrphash, pg, pg_hash);
	} else if (pg == p->p_pgrp)
		return 0;

	if (p->p_pgrp) {
		fixjobc(p, pg, 1);
		fixjobc(p, p->p_pgrp, 0);
		LIST_REMOVE(p, p_pglist);
		if (LIST_EMPTY(&p->p_pgrp->pg_members))
			pgdelete(p->p_pgrp);
	}
	p->p_pgrp = pg;
	LIST_INSERT_HEAD(&pg->pg_members, p, p_pglist);
	return 0;
}

void
leavepgrp(struct proc *p)
{
	struct pgrp *pg = p->p_pgrp;

	if (pg == NULL)
		return;
	LIST_REMOVE(p, p_pglist);
	p->p_pgrp = NULL;
	if (LIST_EMPTY(&pg->pg_members))
		pgdelete(pg);
}

void
pgsignal(struct pgrp *pg, int sig, int checkctty)
{
	struct proc *p;

	if (pg == NULL)
		return;
	LIST_FOREACH(p, &pg->pg_members, p_pglist)
		if (!checkctty || (p->p_flag & P_CONTROLT))
			psignal(p, sig);
}
