/*
 * fcntl(2) POSIX record locks (F_SETLK / F_SETLKW / F_GETLK / F_UNLCK):
 * advisory byte-range locks on vnodes, after 4.4BSD's lockf.
 *
 * Locks belong to a process: every thread and every descriptor the
 * process holds on the file shares them, and POSIX requires that
 * closing ANY descriptor for the file (or process exit) drops all of
 * the process's locks on it — file_locks_revoke() in kern_descrip.c
 * does that on every real close.  Record locks are a separate
 * namespace from flock(2): the two never conflict.
 *
 * advlock_rwl (a sleeping lock: entries are allocated under it) covers
 * every vnode's list.  A blocking F_SETLKW sleeps on advlock_waitchan
 * with it as the interlock; every grant, unlock and revoke wakes all
 * waiters to re-check.  There is deliberately no
 * deadlock detection: two processes can sleep on each other's ranges
 * until a signal interrupts the wait (PCATCH returns EINTR).  Lock
 * ordering across vnodes is not tracked either.
 */
#include <sys/systm.h>
#include <sys/malloc.h>
#include <sys/proc.h>
#include <sys/file.h>
#include <sys/vnode.h>
#include <sys/fcntl.h>
#include <sys/limits.h>
#include <sys/rwlock.h>
#include <machine/cpu.h>

#define OFFMAX	((off_t)0x7fffffffffffffffLL)

struct posixlock {
	LIST_ENTRY(posixlock)	pl_link;
	struct process		*pl_owner;
	off_t			pl_start, pl_end;	/* [start, end); OFFMAX = EOF */
	short			pl_type;	/* F_RDLCK or F_WRLCK */
};

static int advlock_waitchan;
static int advlock_waiters;	/* sleepers on it; advlock_rwl */
static struct rwlock advlock_rwl = RWLOCK_INITIALIZER("advlock");

static int
plock_overlap(off_t s1, off_t e1, off_t s2, off_t e2)
{
	return s1 < e2 && s2 < e1;
}

/* would l block a request for [s,e) of type type by owner? */
static int
plock_conflicts(struct posixlock *l, struct process *owner, off_t s,
    off_t e, short type)
{
	return l->pl_owner != owner && plock_overlap(l->pl_start, l->pl_end,
	    s, e) && (l->pl_type == F_WRLCK || type == F_WRLCK);
}

static struct posixlock *
plock_find(struct vnode *vp, struct process *owner, off_t s, off_t e,
    short type)
{
	struct posixlock *l;

	LIST_FOREACH(l, &vp->v_advlocks, pl_link)
		if (plock_conflicts(l, owner, s, e, type))
			return l;
	return NULL;
}

/*
 * Remove [s,e) from owner's locks on vp, splitting entries that only
 * partly overlap.  Adjacent remainders keep their type.
 */
static void
plock_subtract(struct vnode *vp, struct process *owner, off_t s, off_t e)
{
	struct posixlock *l, *next;

	for (l = LIST_FIRST(&vp->v_advlocks); l != NULL; l = next) {
		next = LIST_NEXT(l, pl_link);
		if (l->pl_owner != owner ||
		    !plock_overlap(l->pl_start, l->pl_end, s, e))
			continue;
		off_t ls = l->pl_start, le = l->pl_end;
		short lt = l->pl_type;
		LIST_REMOVE(l, pl_link);
		free(l, M_TEMP, sizeof(*l));
		if (ls < s) {			/* left remainder */
			struct posixlock *r = malloc(sizeof(*r), M_TEMP,
			    M_WAITOK);
			r->pl_owner = owner;
			r->pl_start = ls;
			r->pl_end = s < le ? s : le;
			r->pl_type = lt;
			LIST_INSERT_HEAD(&vp->v_advlocks, r, pl_link);
		}
		if (e < le) {			/* right remainder */
			struct posixlock *r = malloc(sizeof(*r), M_TEMP,
			    M_WAITOK);
			r->pl_owner = owner;
			r->pl_start = e > ls ? e : ls;
			r->pl_end = le;
			r->pl_type = lt;
			LIST_INSERT_HEAD(&vp->v_advlocks, r, pl_link);
		}
	}
}

/* merge same-owner same-type entries that overlap or touch */
static void
plock_coalesce(struct vnode *vp)
{
	struct posixlock *a, *b;
	int merged;

	do {
		merged = 0;
		LIST_FOREACH(a, &vp->v_advlocks, pl_link) {
			for (b = LIST_NEXT(a, pl_link); b != NULL;
			    b = LIST_NEXT(b, pl_link)) {
				if (a->pl_owner == b->pl_owner &&
				    a->pl_type == b->pl_type &&
				    a->pl_start <= b->pl_end &&
				    b->pl_start <= a->pl_end) {
					if (b->pl_start < a->pl_start)
						a->pl_start = b->pl_start;
					if (b->pl_end > a->pl_end)
						a->pl_end = b->pl_end;
					LIST_REMOVE(b, pl_link);
					free(b, M_TEMP, sizeof(*b));
					merged = 1;
					break;
				}
			}
			if (merged)
				break;
		}
	} while (merged);
}

static void
plock_grant(struct vnode *vp, struct process *owner, off_t s, off_t e,
    short type)
{
	struct posixlock *l = malloc(sizeof(*l), M_TEMP, M_WAITOK);

	plock_subtract(vp, owner, s, e);
	l->pl_owner = owner;
	l->pl_start = s;
	l->pl_end = e;
	l->pl_type = type;
	LIST_INSERT_HEAD(&vp->v_advlocks, l, pl_link);
	plock_coalesce(vp);
	if (advlock_waiters)
		wakeup(&advlock_waitchan);
}

/* drop every lock owner holds on vp; returns 1 if any went away */
static int
plock_revoke(struct vnode *vp, struct process *owner)
{
	struct posixlock *l;
	int dropped = 0;

	for (l = LIST_FIRST(&vp->v_advlocks); l != NULL; ) {
		struct posixlock *next = LIST_NEXT(l, pl_link);
		if (l->pl_owner == owner) {
			LIST_REMOVE(l, pl_link);
			free(l, M_TEMP, sizeof(*l));
			dropped = 1;
		}
		l = next;
	}
	if (dropped && advlock_waiters)
		wakeup(&advlock_waitchan);
	return dropped;
}

/*
 * POSIX: closing any descriptor for a file drops all of the closing
 * process's locks on it, so this runs on every real close (fdclose,
 * fdfree), not just when the last reference goes away.
 */
void
file_locks_revoke(struct file *fp, struct proc *p)
{
	struct vnode *vp;

	if (fp->f_type != DTYPE_VNODE || p == NULL)
		return;
	vp = fp->f_data;
	if (LIST_EMPTY(&vp->v_advlocks))	/* the common case, no lock */
		return;
	rw_enter_write(&advlock_rwl);
	plock_revoke(vp, p->p_p);
	rw_exit_write(&advlock_rwl);
}

static int
plock_range(struct proc *p, struct file *fp, struct flock *fl,
    off_t *start, off_t *end)
{
	struct vnode *vp = fp->f_data;
	off_t base = 0;

	switch (fl->l_whence) {
	case SEEK_SET:
		break;
	case SEEK_CUR:
		base = fp->f_offset;
		break;
	case SEEK_END: {
		struct vattr va;
		int err;

		if ((err = VOP(vp, getattr)(vp, &va)) != 0)
			return err;
		base = va.va_size;
		break;
	}
	default:
		return EINVAL;
	}
	if (fl->l_start < 0 || base > OFFMAX - fl->l_start)
		return EINVAL;
	*start = base + fl->l_start;
	if (fl->l_len < 0)
		return EINVAL;
	if (fl->l_len == 0 || *start > OFFMAX - fl->l_len)
		*end = OFFMAX;
	else
		*end = *start + fl->l_len;
	(void)p;
	return 0;
}

int
posixlock_advlock(struct proc *p, struct file *fp, int cmd, struct flock *fl)
{
	struct vnode *vp = fp->f_data;
	struct process *owner = p->p_p;
	off_t s, e;
	struct posixlock *conflict;
	int err;

	if (fl->l_type != F_RDLCK && fl->l_type != F_WRLCK &&
	    fl->l_type != F_UNLCK)
		return EINVAL;
	if ((err = plock_range(p, fp, fl, &s, &e)) != 0)
		return err;

	if (fl->l_type == F_UNLCK) {
		rw_enter_write(&advlock_rwl);
		plock_subtract(vp, owner, s, e);
		plock_coalesce(vp);
		if (advlock_waiters)
			wakeup(&advlock_waitchan);
		rw_exit_write(&advlock_rwl);
		return 0;
	}

	/* POSIX: a read lock needs a readable fd, write a writable one */
	if ((fl->l_type == F_WRLCK && !(fp->f_flag & FWRITE)) ||
	    (fl->l_type == F_RDLCK && !(fp->f_flag & FREAD)))
		return EBADF;

	rw_enter_write(&advlock_rwl);
	for (;;) {
		conflict = plock_find(vp, owner, s, e, fl->l_type);
		if (conflict == NULL)
			break;
		if (cmd == F_SETLK)
			err = EAGAIN;
		else {
			advlock_waiters++;
			err = rwsleep(&advlock_waitchan, &advlock_rwl,
			    PWAIT | PCATCH, "plock", 0);
			advlock_waiters--;
		}
		if (err) {
			rw_exit_write(&advlock_rwl);
			return err;
		}
	}
	plock_grant(vp, owner, s, e, fl->l_type);
	rw_exit_write(&advlock_rwl);
	return 0;
}

int
posixlock_getlk(struct proc *p, struct file *fp, struct flock *fl)
{
	struct vnode *vp = fp->f_data;
	off_t s, e;
	struct posixlock *l;
	short qtype = fl->l_type;
	int err;

	if (fl->l_type != F_RDLCK && fl->l_type != F_WRLCK &&
	    fl->l_type != F_UNLCK)
		return EINVAL;
	if ((err = plock_range(p, fp, fl, &s, &e)) != 0)
		return err;

	fl->l_type = F_UNLCK;
	rw_enter_read(&advlock_rwl);
	LIST_FOREACH(l, &vp->v_advlocks, pl_link) {
		if (plock_conflicts(l, p->p_p, s, e, qtype)) {
			fl->l_type = l->pl_type;
			fl->l_pid = l->pl_owner->ps_pid;
			fl->l_start = l->pl_start;
			fl->l_len = l->pl_end == OFFMAX ? 0 :
			    l->pl_end - l->pl_start;
			fl->l_whence = SEEK_SET;
			break;
		}
	}
	rw_exit_read(&advlock_rwl);
	return 0;
}
