/*
 * System V semaphores, after OpenBSD's sysv_sem.c.  semop() applies a
 * whole operation vector or nothing: if one operation would block, the
 * ones already applied are rolled back and the caller sleeps on the
 * set.  SEM_UNDO adjustments are kept per process (by pid) and applied
 * by semexit() from exit1().
 */
#include <sys/systm.h>
#include <sys/malloc.h>
#include <sys/rwlock.h>
#include <sys/proc.h>
#include <sys/queue.h>
#include <sys/ipc.h>
#include <sys/sem.h>
#include <machine/cpu.h>


static struct rwlock sem_lock = RWLOCK_INITIALIZER("sysvsem");
#define SEMMNI		64
#define SEMMNS		1024
#define SEMMSL		256
#define SEMOPM		100
#define SEMUME		16
#define SEMMNU		128

struct undo {
	short	un_adjval;
	short	un_num;
	int	un_id;
};

struct sem_undo {
	SLIST_ENTRY(sem_undo) un_next;
	pid_t		un_pid;
	int		un_cnt;
	struct undo	un_ent[SEMUME];
};

struct seminfo seminfo = {
	SEMMNI, SEMMNS, SEMMNU, SEMMSL, SEMOPM, SEMUME,
	sizeof(struct sem_undo), SEMVMX, SEMAEM
};

struct semaset {
	struct semid_ds	 ds;		/* sem_base points into ours */
	struct sem	*base;
};

static struct semaset *sema[SEMMNI];
static u_short semseq[SEMMNI];
static int semtot;
static int nundo;
static SLIST_HEAD(, sem_undo) undohead = SLIST_HEAD_INITIALIZER(undohead);

static struct semaset *
sem_find(int semid)
{
	int ix = IPCID_TO_IX(semid);
	struct semaset *s;

	if (ix < 0 || ix >= SEMMNI || (s = sema[ix]) == NULL)
		return NULL;
	if (s->ds.sem_perm.seq != IPCID_TO_SEQ(semid))
		return NULL;
	return s;
}

static struct sem_undo *
undo_find(pid_t pid, int create)
{
	struct sem_undo *u;

	SLIST_FOREACH(u, &undohead, un_next)
		if (u->un_pid == pid)
			return u;
	if (!create || nundo >= SEMMNU)
		return NULL;
	u = malloc(sizeof(*u), M_DEVBUF, M_WAITOK | M_ZERO);
	u->un_pid = pid;
	SLIST_INSERT_HEAD(&undohead, u, un_next);
	nundo++;
	return u;
}

static void
undo_free(struct sem_undo *u)
{
	SLIST_REMOVE(&undohead, u, sem_undo, un_next);
	free(u, M_DEVBUF, sizeof(*u));
	nundo--;
}

/* Add adjval to the undo entry for (semid, semnum); 0 entries vanish. */
static int
undo_adjust(pid_t pid, int semid, int semnum, int adjval)
{
	struct sem_undo *u;
	int i;

	if ((u = undo_find(pid, adjval != 0)) == NULL)
		return adjval ? ENOSPC : 0;
	for (i = 0; i < u->un_cnt; i++)
		if (u->un_ent[i].un_id == semid &&
		    u->un_ent[i].un_num == semnum)
			break;
	if (i < u->un_cnt) {
		int v = u->un_ent[i].un_adjval + adjval;
		if (v > SEMAEM || v < -SEMAEM)
			return ERANGE;
		u->un_ent[i].un_adjval = (short)v;
		if (v == 0)
			u->un_ent[i] = u->un_ent[--u->un_cnt];
	} else if (adjval) {
		if (u->un_cnt >= SEMUME)
			return EINVAL;
		u->un_ent[u->un_cnt].un_id = semid;
		u->un_ent[u->un_cnt].un_num = (short)semnum;
		u->un_ent[u->un_cnt].un_adjval = (short)adjval;
		u->un_cnt++;
	}
	if (u->un_cnt == 0)
		undo_free(u);
	return 0;
}

/* Forget undo entries for a set (semnum -1) or one semaphore. */
static void
undo_clear(int semid, int semnum)
{
	struct sem_undo *u, *nu;

	for (u = SLIST_FIRST(&undohead); u; u = nu) {
		nu = SLIST_NEXT(u, un_next);
		for (int i = 0; i < u->un_cnt; )
			if (u->un_ent[i].un_id == semid && (semnum == -1 ||
			    u->un_ent[i].un_num == semnum))
				u->un_ent[i] = u->un_ent[--u->un_cnt];
			else
				i++;
		if (u->un_cnt == 0)
			undo_free(u);
	}
}

static int
sys_semget_l(struct proc *p, uint64_t *args, register_t *retval)
{
	key_t key = (key_t)args[0];
	int nsems = (int)args[1], flg = (int)args[2], ix, err;
	struct semaset *s;

	if (key != IPC_PRIVATE) {
		for (ix = 0; ix < SEMMNI; ix++)
			if (sema[ix] && sema[ix]->ds.sem_perm.key == key)
				break;
		if (ix < SEMMNI) {
			s = sema[ix];
			if ((flg & (IPC_CREAT | IPC_EXCL)) ==
			    (IPC_CREAT | IPC_EXCL))
				return EEXIST;
			if ((err = ipcperm(p->p_ucred, &s->ds.sem_perm,
			    flg & 0700)) != 0)
				return err;
			if (nsems < 0 || nsems > s->ds.sem_nsems)
				return EINVAL;
			retval[0] = IXSEQ_TO_IPCID(ix, s->ds.sem_perm);
			return 0;
		}
		if (!(flg & IPC_CREAT))
			return ENOENT;
	}
	if (nsems <= 0 || nsems > SEMMSL)
		return EINVAL;
	if (semtot + nsems > SEMMNS)
		return ENOSPC;
	for (ix = 0; ix < SEMMNI && sema[ix]; ix++)
		;
	if (ix == SEMMNI)
		return ENOSPC;
	s = malloc(sizeof(*s), M_DEVBUF, M_WAITOK | M_ZERO);
	s->base = malloc(nsems * sizeof(struct sem), M_DEVBUF,
	    M_WAITOK | M_ZERO);
	if (sema[ix] != NULL) {		/* slept in malloc: slot taken */
		free(s->base, M_DEVBUF, nsems * sizeof(struct sem));
		free(s, M_DEVBUF, sizeof(*s));
		return EAGAIN;
	}
	sema[ix] = s;
	semtot += nsems;
	s->ds.sem_perm.key = key;
	s->ds.sem_perm.cuid = s->ds.sem_perm.uid = p->p_ucred->cr_uid;
	s->ds.sem_perm.cgid = s->ds.sem_perm.gid = p->p_ucred->cr_gid;
	s->ds.sem_perm.mode = flg & 0777;
	s->ds.sem_perm.seq = semseq[ix] = (semseq[ix] + 1) & 0x7fff;
	s->ds.sem_nsems = (u_short)nsems;
	s->ds.sem_ctime = sysv_now();
	retval[0] = IXSEQ_TO_IPCID(ix, s->ds.sem_perm);
	return 0;
}

static int
sys_semop_l(struct proc *p, uint64_t *args, register_t *retval)
{
	int semid = (int)args[0], err, i, j, do_wakeup, do_undos;
	size_t nsops = (size_t)args[2];
	struct sembuf sops_s[16], *sops = sops_s, *sopptr = NULL;
	struct semaset *s;
	struct sem *semptr = NULL;

	if (nsops == 0)
		return 0;
	if (nsops > SEMOPM)
		return E2BIG;
	if (nsops > nitems(sops_s))
		sops = malloc(nsops * sizeof(*sops), M_TEMP, M_WAITOK);
	if ((err = copyin((void *)args[1], sops, nsops * sizeof(*sops))))
		goto out;
again:
	if ((s = sem_find(semid)) == NULL) {
		err = EINVAL;
		goto out;
	}
	do_undos = 0;
	for (i = 0; i < (int)nsops; i++) {
		if (sops[i].sem_num >= s->ds.sem_nsems) {
			err = EFBIG;
			goto out;
		}
		if (sops[i].sem_flg & SEM_UNDO)
			do_undos = 1;
	}
	for (i = 0; i < (int)nsops; i++)
		if ((err = ipcperm(p->p_ucred, &s->ds.sem_perm,
		    sops[i].sem_op ? IPC_W : IPC_R)) != 0)
			goto out;

	/* try the whole vector; roll back at the first one that blocks */
	do_wakeup = 0;
	for (i = 0; i < (int)nsops; i++) {
		sopptr = &sops[i];
		semptr = &s->base[sopptr->sem_num];
		if (sopptr->sem_op < 0) {
			if ((int)semptr->semval + sopptr->sem_op < 0)
				break;
			semptr->semval += sopptr->sem_op;
			if (semptr->semval == 0 && semptr->semzcnt > 0)
				do_wakeup = 1;
		} else if (sopptr->sem_op == 0) {
			if (semptr->semval > 0)
				break;
		} else {
			if ((int)semptr->semval + sopptr->sem_op > SEMVMX) {
				err = ERANGE;
				break;
			}
			if (semptr->semncnt > 0)
				do_wakeup = 1;
			semptr->semval += sopptr->sem_op;
		}
	}
	if (i < (int)nsops) {
		for (j = 0; j < i; j++)
			s->base[sops[j].sem_num].semval -= sops[j].sem_op;
		if (err)
			goto out;
		if (sopptr->sem_flg & IPC_NOWAIT) {
			err = EAGAIN;
			goto out;
		}
		if (sopptr->sem_op == 0)
			semptr->semzcnt++;
		else
			semptr->semncnt++;
		err = rwsleep(s, &sem_lock, PCATCH, "semwait", 0);
		/* the set may be gone, or reused under another id */
		if (sem_find(semid) != s) {
			err = EIDRM;
			goto out;
		}
		if (sopptr->sem_op == 0)
			semptr->semzcnt--;
		else
			semptr->semncnt--;
		if (err) {
			err = EINTR;
			goto out;
		}
		goto again;
	}

	if (do_undos) {
		for (i = 0; i < (int)nsops; i++) {
			if (!(sops[i].sem_flg & SEM_UNDO) || !sops[i].sem_op)
				continue;
			err = undo_adjust(p->p_p->ps_pid, semid, sops[i].sem_num,
			    -sops[i].sem_op);
			if (err)
				break;
		}
		if (err) {
			/* back out the undo entries and the operations */
			for (j = 0; j < i; j++)
				if ((sops[j].sem_flg & SEM_UNDO) &&
				    sops[j].sem_op)
					undo_adjust(p->p_p->ps_pid, semid,
					    sops[j].sem_num, sops[j].sem_op);
			for (j = 0; j < (int)nsops; j++)
				s->base[sops[j].sem_num].semval -=
				    sops[j].sem_op;
			goto out;
		}
	}
	for (i = 0; i < (int)nsops; i++)
		s->base[sops[i].sem_num].sempid = p->p_p->ps_pid;
	s->ds.sem_otime = sysv_now();
	if (do_wakeup)
		wakeup(s);
	retval[0] = 0;
out:
	if (sops != sops_s)
		free(sops, M_TEMP, nsops * sizeof(*sops));
	return err;
}

static void
sem_remove(int ix)
{
	struct semaset *s = sema[ix];
	int semid = IXSEQ_TO_IPCID(ix, s->ds.sem_perm);

	undo_clear(semid, -1);
	semtot -= s->ds.sem_nsems;
	sema[ix] = NULL;
	wakeup(s);			/* sleepers see EIDRM */
	free(s->base, M_DEVBUF, s->ds.sem_nsems * sizeof(struct sem));
	free(s, M_DEVBUF, sizeof(*s));
}

static int
sys___semctl_l(struct proc *p, uint64_t *args, register_t *retval)
{
	int semid = (int)args[0], semnum = (int)args[1], cmd = (int)args[2];
	union semun *uarg = (union semun *)args[3], arg;
	struct semaset *s;
	struct semid_ds ds;
	unsigned short *vals = NULL;
	int err = 0, n;

	if ((s = sem_find(semid)) == NULL)
		return EINVAL;
	if (cmd == IPC_STAT || cmd == IPC_SET || cmd == GETALL ||
	    cmd == SETVAL || cmd == SETALL) {
		if (uarg == NULL)
			return EINVAL;
		if ((err = copyin(uarg, &arg, sizeof(arg))) != 0)
			return err;
	}
	n = s->ds.sem_nsems;
	switch (cmd) {
	case IPC_RMID:
		if ((err = ipcperm(p->p_ucred, &s->ds.sem_perm, IPC_M)) != 0)
			return err;
		sem_remove(IPCID_TO_IX(semid));
		return 0;
	case IPC_SET:
		if ((err = ipcperm(p->p_ucred, &s->ds.sem_perm, IPC_M)) != 0)
			return err;
		if ((err = copyin(arg.buf, &ds, sizeof(ds))) != 0)
			return err;
		s->ds.sem_perm.uid = ds.sem_perm.uid;
		s->ds.sem_perm.gid = ds.sem_perm.gid;
		s->ds.sem_perm.mode = (s->ds.sem_perm.mode & ~0777) |
		    (ds.sem_perm.mode & 0777);
		s->ds.sem_ctime = sysv_now();
		return 0;
	case IPC_STAT:
		if ((err = ipcperm(p->p_ucred, &s->ds.sem_perm, IPC_R)) != 0)
			return err;
		ds = s->ds;
		ds.sem_base = NULL;
		return copyout(&ds, arg.buf, sizeof(ds));
	}
	if ((err = ipcperm(p->p_ucred, &s->ds.sem_perm,
	    (cmd == SETVAL || cmd == SETALL) ? IPC_W : IPC_R)) != 0)
		return err;
	if (cmd != GETALL && cmd != SETALL && (semnum < 0 || semnum >= n))
		return EINVAL;
	switch (cmd) {
	case GETNCNT:
		retval[0] = s->base[semnum].semncnt;
		return 0;
	case GETPID:
		retval[0] = s->base[semnum].sempid;
		return 0;
	case GETVAL:
		retval[0] = s->base[semnum].semval;
		return 0;
	case GETZCNT:
		retval[0] = s->base[semnum].semzcnt;
		return 0;
	case SETVAL:
		if (arg.val < 0 || arg.val > SEMVMX)
			return ERANGE;
		s->base[semnum].semval = (u_short)arg.val;
		undo_clear(semid, semnum);
		s->ds.sem_ctime = sysv_now();
		wakeup(s);
		return 0;
	case GETALL:
	case SETALL:
		vals = malloc(n * sizeof(*vals), M_TEMP, M_WAITOK);
		if (cmd == GETALL) {
			for (int i = 0; i < n; i++)
				vals[i] = s->base[i].semval;
			err = copyout(vals, arg.array, n * sizeof(*vals));
		} else if ((err = copyin(arg.array, vals,
		    n * sizeof(*vals))) == 0) {
			if (sem_find(semid) != s)	/* copyin may sleep */
				err = EIDRM;
			for (int i = 0; !err && i < n; i++)
				if (vals[i] > SEMVMX)
					err = ERANGE;
			for (int i = 0; !err && i < n; i++)
				s->base[i].semval = vals[i];
			if (!err) {
				undo_clear(semid, -1);
				s->ds.sem_ctime = sysv_now();
				wakeup(s);
			}
		}
		free(vals, M_TEMP, n * sizeof(*vals));
		return err;
	}
	return EINVAL;
}

/* Process exit: apply its SEM_UNDO adjustments. */
static void
semexit_l(struct proc *p)
{
	struct sem_undo *u = undo_find(p->p_p->ps_pid, 0);
	struct semaset *s;

	if (u == NULL)
		return;
	for (int i = 0; i < u->un_cnt; i++) {
		struct undo *e = &u->un_ent[i];
		if ((s = sem_find(e->un_id)) == NULL ||
		    e->un_num >= s->ds.sem_nsems)
			continue;
		struct sem *sp = &s->base[e->un_num];
		int v = (int)sp->semval + e->un_adjval;
		sp->semval = (u_short)(v < 0 ? 0 : v > SEMVMX ? SEMVMX : v);
		sp->sempid = p->p_p->ps_pid;
		wakeup(s);
	}
	undo_free(u);
}

static int
sysctl_sysvsem_l(int *mib, u_int namelen, void *uold, size_t *oldlen)
{
	struct semid_ds *ds;
	int err;

	if (mib != NULL) {		/* kern.seminfo.* */
		int v;
		if (namelen != 1)
			return ENOTDIR;
		switch (mib[0]) {
		case KERN_SEMINFO_SEMMNI: v = seminfo.semmni; break;
		case KERN_SEMINFO_SEMMNS: v = seminfo.semmns; break;
		case KERN_SEMINFO_SEMMNU: v = seminfo.semmnu; break;
		case KERN_SEMINFO_SEMMSL: v = seminfo.semmsl; break;
		case KERN_SEMINFO_SEMOPM: v = seminfo.semopm; break;
		case KERN_SEMINFO_SEMUME: v = seminfo.semume; break;
		case KERN_SEMINFO_SEMUSZ: v = seminfo.semusz; break;
		case KERN_SEMINFO_SEMVMX: v = seminfo.semvmx; break;
		case KERN_SEMINFO_SEMAEM: v = seminfo.semaem; break;
		default: return EOPNOTSUPP;
		}
		return sysctl_out(uold, oldlen, &v, sizeof(v));
	}
	ds = malloc(SEMMNI * sizeof(*ds), M_TEMP, M_WAITOK | M_ZERO);
	for (int i = 0; i < SEMMNI; i++)
		if (sema[i]) {
			ds[i] = sema[i]->ds;
			ds[i].sem_base = NULL;
		}
	err = sysvipc_dump(uold, oldlen, &seminfo, sizeof(seminfo), ds,
	    sizeof(*ds), SEMMNI);
	free(ds, M_TEMP, SEMMNI * sizeof(*ds));
	return err;
}

/* everything above runs with sem_lock held (a sleeping rwlock: copyin may fault) */

int
sys_semget(struct proc *p, uint64_t *args, register_t *retval)
{
	int r;

	rw_enter_write(&sem_lock);
	r = sys_semget_l(p, args, retval);
	rw_exit_write(&sem_lock);
	return r;
}

int
sys_semop(struct proc *p, uint64_t *args, register_t *retval)
{
	int r;

	rw_enter_write(&sem_lock);
	r = sys_semop_l(p, args, retval);
	rw_exit_write(&sem_lock);
	return r;
}

int
sys___semctl(struct proc *p, uint64_t *args, register_t *retval)
{
	int r;

	rw_enter_write(&sem_lock);
	r = sys___semctl_l(p, args, retval);
	rw_exit_write(&sem_lock);
	return r;
}

int
sysctl_sysvsem(int *mib, u_int namelen, void *uold, size_t *oldlen)
{
	int r;

	rw_enter_write(&sem_lock);
	r = sysctl_sysvsem_l(mib, namelen, uold, oldlen);
	rw_exit_write(&sem_lock);
	return r;
}

void
semexit(struct proc *p)
{
	if (SLIST_EMPTY(&undohead))	/* racy peek: our own undos can't */
		return;			/* appear while we are exiting */
	rw_enter_write(&sem_lock);
	semexit_l(p);
	rw_exit_write(&sem_lock);
}
