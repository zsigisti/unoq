/*
 * flock(2): advisory whole-file locks tied to the open file
 * description, so dup()/fork() share one lock.  The lock identity is
 * f_data (the vnode, pipe or socket), which two independent opens of
 * the same file share; f_data == NULL falls back to the file itself.
 *
 * The giant lock serialises the table; tsleep drops it while a
 * blocking flock waits, and every release path wakes the waiters.
 */
#include <sys/systm.h>
#include <sys/malloc.h>
#include <sys/proc.h>
#include <sys/file.h>
#include <sys/fcntl.h>

struct flockent {
	struct file		*fp;
	void			*key;
	int			 type;	/* LOCK_SH or LOCK_EX */
	LIST_ENTRY(flockent)	 link;
};

static LIST_HEAD(, flockent) flockhead = LIST_HEAD_INITIALIZER(flockhead);
static int flock_waitchan;

static void *
flock_key(struct file *fp)
{
	return fp->f_data != NULL ? fp->f_data : (void *)fp;
}

/* does another open file description hold a conflicting lock on key? */
static int
flock_conflict(void *key, struct file *fp, int type)
{
	struct flockent *e;

	LIST_FOREACH(e, &flockhead, link)
		if (e->key == key && e->fp != fp &&
		    (e->type == LOCK_EX || type == LOCK_EX))
			return 1;
	return 0;
}

static int
flock_drop(struct file *fp)
{
	struct flockent *e;

	LIST_FOREACH(e, &flockhead, link)
		if (e->fp == fp) {
			LIST_REMOVE(e, link);
			free(e, M_TEMP, sizeof(*e));
			return 1;
		}
	return 0;
}

/* last reference gone (frele): the description's lock dies with it */
void
flock_forget(struct file *fp)
{
	if (flock_drop(fp))
		wakeup(&flock_waitchan);
}

int
flock_lock(struct file *fp, int op)
{
	struct flockent *e;
	void *key;
	int type, err = 0;

	if (op & LOCK_UN) {
		if (flock_drop(fp))
			wakeup(&flock_waitchan);
		return 0;
	}
	if (op & LOCK_EX)
		type = LOCK_EX;
	else if (op & LOCK_SH)
		type = LOCK_SH;
	else
		return EINVAL;
	if (op & ~(LOCK_SH | LOCK_EX | LOCK_NB))
		return EINVAL;

	key = flock_key(fp);
	for (;;) {
		if (!flock_conflict(key, fp, type))
			break;
		if (op & LOCK_NB)
			return EWOULDBLOCK;
		if ((err = tsleep(&flock_waitchan, PWAIT | PCATCH,
		    "flock", 0)) != 0)
			return err;
	}

	flock_drop(fp);
	e = malloc(sizeof(*e), M_TEMP, M_WAITOK);
	e->fp = fp;
	e->key = key;
	e->type = type;
	LIST_INSERT_HEAD(&flockhead, e, link);
	return 0;
}
