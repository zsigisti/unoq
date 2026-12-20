/*
 * SIGIO/SIGURG asynchronous-I/O ownership, after OpenBSD's kern_sigio.c.
 *
 * A struct sigio_ref names where signals for one object (socket, pipe
 * end, fifo direction, tty) go; the struct sigio behind it hangs on the
 * target process's ps_sigio list or the target group's pg_sigiolist, so
 * the registration dies with its owner: process teardown and pgdelete()
 * dispose their lists, clearing every back-pointer.
 *
 * The giant lock serialises all of this; nothing here sleeps.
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
	struct sigio *sigio = src->sir_sigio, *new;

	sigio_init(dst);
	if (sigio == NULL)
		return;
	new = malloc(sizeof(*new), M_TEMP, M_WAITOK);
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
}

void
sigio_free(struct sigio_ref *sir)
{
	struct sigio *sigio = sir->sir_sigio;

	if (sigio == NULL)
		return;
	LIST_REMOVE(sigio, sio_pgsigio);
	free(sigio, M_TEMP, sizeof(*sigio));
	sir->sir_sigio = NULL;
}

void
sigio_getown(struct sigio_ref *sir, u_long cmd, caddr_t data)
{
	struct sigio *sigio = sir->sir_sigio;
	pid_t pid = 0;

	if (sigio != NULL) {
		if (sigio->sio_u.siu_proc != NULL)
			pid = sigio->sio_u.siu_proc->ps_pid;
		else
			pid = -sigio->sio_u.siu_pgrp->pg_id;
	}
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
	struct sigio *sigio;
	struct process *pr = NULL;
	struct pgrp *pg = NULL;
	pid_t pid = *(int *)data;
	pid_t pgid = 0;

	if (pid > 0) {
		if ((pr = prfind(pid)) == NULL)
			return ESRCH;
	} else {
		pgid = pid < 0 ? -pid : p->p_p->ps_pgrp->pg_id;
		if ((pg = pgfind(pgid)) == NULL)
			return ESRCH;
	}

	sigio_free(sir);
	sigio = malloc(sizeof(*sigio), M_TEMP, M_WAITOK);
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
	return 0;
}

void
pgsigio(struct sigio_ref *sir, int sig, int checkctty)
{
	struct sigio *sigio;

	/*
	 * Process and group state is under the giant lock, and softnet
	 * (sowakeup) calls this without it.  The lock is recursive.
	 */
	KERNEL_LOCK();
	if ((sigio = sir->sir_sigio) != NULL) {
		if (sigio->sio_u.siu_proc != NULL)
			prsignal(sigio->sio_u.siu_proc, sig);
		else
			pgsignal(sigio->sio_u.siu_pgrp, sig, checkctty);
	}
	KERNEL_UNLOCK();
}
