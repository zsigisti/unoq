/*
 * flock(2): advisory whole-file locks tied to the open file
 * description, so dup()/fork() share one lock.  The lock identity is
 * f_data (the vnode, pipe or socket), which two independent opens of
 * the same file share; f_data == NULL falls back to the file itself.
 *
 * flock_mtx covers the table; a blocking flock sleeps with it as the
 * interlock, and every release path wakes the waiters.  Entries are
 * allocated and freed outside it.
 */
#include <sys/systm.h>
#include <sys/malloc.h>
#include <sys/proc.h>
#include <sys/file.h>
#include <sys/fcntl.h>
#include <sys/mutex.h>

struct flockent {
	struct file		*fp;
	void			*key;
	int			 type;	/* LOCK_SH or LOCK_EX */
	LIST_ENTRY(flockent)	 link;
};

static LIST_HEAD(, flockent) flockhead = LIST_HEAD_INITIALIZER(flockhead);
static struct mutex flock_mtx = MUTEX_INITIALIZER_FLAGS(IPL_HIGH, "flock", 0);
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

	MUTEX_ASSERT_LOCKED(&flock_mtx);
	LIST_FOREACH(e, &flockhead, link)
		if (e->key == key && e->fp != fp &&
		    (e->type == LOCK_EX || type == LOCK_EX))
			return 1;
	return 0;
}

/* fp's entry out of the table (flock_mtx held); the caller frees it */
static struct flockent *
flock_drop(struct file *fp)
{
	struct flockent *e;

	MUTEX_ASSERT_LOCKED(&flock_mtx);
	LIST_FOREACH(e, &flockhead, link)
		if (e->fp == fp) {
			LIST_REMOVE(e, link);
			return e;
		}
	return NULL;
}

static void
flock_unlock(struct file *fp)
{
	struct flockent *e;

	mtx_enter(&flock_mtx);
	e = flock_drop(fp);
	mtx_leave(&flock_mtx);
	if (e != NULL) {
		free(e, M_TEMP, sizeof(*e));
		wakeup(&flock_waitchan);
	}
}

/* last reference gone (frele): the description's lock dies with it */
void
flock_forget(struct file *fp)
{
	flock_unlock(fp);
}

int
flock_lock(struct file *fp, int op)
{
	struct flockent *e, *old;
	void *key;
	int type, err = 0;

	if (op & LOCK_UN) {
		flock_unlock(fp);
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
	e = malloc(sizeof(*e), M_TEMP, M_WAITOK);
	e->fp = fp;
	e->key = key;
	e->type = type;
	mtx_enter(&flock_mtx);
	while (flock_conflict(key, fp, type)) {
		if (op & LOCK_NB)
			err = EWOULDBLOCK;
		else
			err = msleep(&flock_waitchan, &flock_mtx,
			    PWAIT | PCATCH, "flock", 0);
		if (err) {
			mtx_leave(&flock_mtx);
			free(e, M_TEMP, sizeof(*e));
			return err;
		}
	}
	old = flock_drop(fp);
	LIST_INSERT_HEAD(&flockhead, e, link);
	mtx_leave(&flock_mtx);
	if (old != NULL)
		free(old, M_TEMP, sizeof(*old));
	return 0;
}
