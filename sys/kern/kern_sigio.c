/*
 * SIGIO/SIGURG asynchronous-I/O ownership, after OpenBSD's kern_sigio.c.
 *
 * A struct sigio_ref names where signals for one object (socket, pipe
 * end, fifo direction, tty) go; the struct sigio behind it hangs on the
 * target process's ps_sigio list or the target group's pg_sigiolist, so
 * the registration dies with its owner: process teardown and pgdelete()
 * dispose their lists, clearing every back-pointer.
 *
 * proctree_mtx covers all of it (the registrations hang off processes
 * and groups, which it covers too); allocation happens outside it.
 */
#include <sys/systm.h>
#include <sys/malloc.h>
#include <sys/proc.h>
#include <sys/sigio.h>
#include <machine/cpu.h>

/* the owner died or the group emptied: drop every registration */
void
sigio_dispose(struct sigiolst *list)
{
	struct sigio *sigio;

	PROCTREE_ASSERT();
	while ((sigio = LIST_FIRST(list)) != NULL) {
		LIST_REMOVE(sigio, sio_pgsigio);
		if (sigio->sio_myref != NULL)
			*sigio->sio_myref = NULL;
		free(sigio, M_TEMP, sizeof(*sigio));
	}
}

/* same, for callers that only have the list (process/pgrp teardown) */
void
sigio_freelist(struct sigiolst *list)
{
	sigio_dispose(list);
}

void
sigio_copy(struct sigio_ref *dst, struct sigio_ref *src)
{
	struct sigio *sigio, *new;

	sigio_init(dst);
	if (src->sir_sigio == NULL)	/* unlocked peek: a hint */
		return;
	new = malloc(sizeof(*new), M_TEMP, M_WAITOK);
	PROCTREE_LOCK();
	if ((sigio = src->sir_sigio) == NULL) {
		PROCTREE_UNLOCK();
		free(new, M_TEMP, sizeof(*new));
		return;
	}
	new->sio_u = sigio->sio_u;
	new->sio_ucred = sigio->sio_ucred;
	new->sio_pgid = sigio->sio_pgid;
	new->sio_myref = &dst->sir_sigio;	/* struct sigio ** */
	if (sigio->sio_u.siu_proc != NULL)
		LIST_INSERT_HEAD(&sigio->sio_u.siu_proc->ps_sigio, new,
		    sio_pgsigio);
	else
		LIST_INSERT_HEAD(&sigio->sio_u.siu_pgrp->pg_sigiolist, new,
		    sio_pgsigio);
	dst->sir_sigio = new;
	PROCTREE_UNLOCK();
}

void
sigio_free(struct sigio_ref *sir)
{
	struct sigio *sigio;

	PROCTREE_LOCK();
	if ((sigio = sir->sir_sigio) != NULL) {
		LIST_REMOVE(sigio, sio_pgsigio);
		sir->sir_sigio = NULL;
	}
	PROCTREE_UNLOCK();
	if (sigio != NULL)
		free(sigio, M_TEMP, sizeof(*sigio));
}

/* sigio_free with proctree_mtx held; returns the record to free */
static struct sigio *
sigio_unlink(struct sigio_ref *sir)
{
	struct sigio *sigio = sir->sir_sigio;

	PROCTREE_ASSERT();
	if (sigio != NULL) {
		LIST_REMOVE(sigio, sio_pgsigio);
		sir->sir_sigio = NULL;
	}
	return sigio;
}

void
sigio_getown(struct sigio_ref *sir, u_long cmd, caddr_t data)
{
	struct sigio *sigio;
	pid_t pid = 0;

	PROCTREE_LOCK();
	if ((sigio = sir->sir_sigio) != NULL) {
		if (sigio->sio_u.siu_proc != NULL)
			pid = sigio->sio_u.siu_proc->ps_pid;
		else
			pid = -sigio->sio_u.siu_pgrp->pg_id;
	}
	PROCTREE_UNLOCK();
	*(int *)data = pid;
}

/*
 * F_SETOWN/FIOSETOWN: arg > 0 names a process, arg < 0 a process group,
 * arg == 0 the caller's own group.  The old registration is replaced.
 */
int
sigio_setown(struct sigio_ref *sir, u_long cmd, caddr_t data)
{
	struct proc *p = curproc;
	struct sigio *sigio, *old;
	struct process *pr = NULL;
	struct pgrp *pg = NULL;
	pid_t pid = *(int *)data;
	pid_t pgid = 0;

	sigio = malloc(sizeof(*sigio), M_TEMP, M_WAITOK);
	PROCTREE_LOCK();
	if (pid > 0) {
		pr = prfind(pid);
	} else {
		pgid = pid < 0 ? -pid : p->p_p->ps_pgrp->pg_id;
		pg = pgfind(pgid);
	}
	if (pr == NULL && pg == NULL) {
		PROCTREE_UNLOCK();
		free(sigio, M_TEMP, sizeof(*sigio));
		return ESRCH;
	}

	old = sigio_unlink(sir);
	sigio->sio_ucred = NULL;
	sigio->sio_pgid = pr != NULL ? pid : -pgid;
	sigio->sio_myref = &sir->sir_sigio;
	if (pr != NULL) {
		sigio->sio_u.siu_proc = pr;
		LIST_INSERT_HEAD(&pr->ps_sigio, sigio, sio_pgsigio);
	} else {
		sigio->sio_u.siu_pgrp = pg;
		LIST_INSERT_HEAD(&pg->pg_sigiolist, sigio, sio_pgsigio);
	}
	sir->sir_sigio = sigio;
	PROCTREE_UNLOCK();
	if (old != NULL)
		free(old, M_TEMP, sizeof(*old));
	return 0;
}

void
pgsigio(struct sigio_ref *sir, int sig, int checkctty)
{
	struct sigio *sigio;

	if (sir->sir_sigio == NULL)	/* the common case, no lock */
		return;
	PROCTREE_LOCK();	/* prsignal and pgsignal run under it */
	if ((sigio = sir->sir_sigio) != NULL) {
		if (sigio->sio_u.siu_proc != NULL)
			prsignal(sigio->sio_u.siu_proc, sig);
		else
			pgsignal(sigio->sio_u.siu_pgrp, sig, checkctty);
	}
	PROCTREE_UNLOCK();
}
