/*
 * futex(2), __thrsleep/__thrwakeup and thread names.
 *
 * The queues are under ftlock, a sleeping rwlock as in OpenBSD:
 * futex_wait reads the user word and gets on the sleep queue without
 * letting go of it (rwsleep drops it only once asleep), so a FUTEX_WAKE
 * (which needs it) cannot slip in between.  The user word is read with
 * ftlock held, so a fault there takes vm_lock after it; the key lookup
 * (vm_lock too) happens before.  __thrsleep's queue works the same.  Waiters are records on the waiting thread's
 * stack, as in OpenBSD's sys_futex.c; a waker clears ft_proc and wakes
 * the record, a requeue rewrites its key.
 */
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/futex.h>
#include <sys/rwlock.h>
#include <sys/mman.h>
#include <machine/cpu.h>
#include <uvm/uvm_extern.h>

#define SYSARGS	struct proc *p, uint64_t *args, register_t *retval


struct futex {
	TAILQ_ENTRY(futex)	 ft_entry;
	struct process		*ft_ps;		/* NULL: shared memory key */
	uintptr_t		 ft_off;	/* va, or pa for shared */
	struct proc		*ft_proc;	/* NULL once woken */
	paddr_t			 ft_pa;		/* shared: a reference, or 0 */
};

static TAILQ_HEAD(, futex) futexq = TAILQ_HEAD_INITIALIZER(futexq);
static struct rwlock ftlock = RWLOCK_INITIALIZER("futex");

/*
 * Private futexes (all librthread uses) are keyed by process and
 * address.  A shared futex in a MAP_SHARED mapping is keyed by the
 * physical address, so processes that share the frame meet.  The key has
 * a reference to it (futex_unkey): a file's page could otherwise be
 * written back while everybody sleeps, and be another frame afterwards.
 */
static int
futex_key(struct proc *p, uint32_t *uaddr, int flags, struct futex *f)
{
	struct vmspace *vm = p->p_vmspace;
	struct vm_map_entry *e;
	vaddr_t va = (vaddr_t)uaddr;
	paddr_t pa;

	if (va & 3)
		return EINVAL;
	f->ft_ps = p->p_p;
	f->ft_off = va;
	f->ft_pa = 0;
	if (flags & FUTEX_PRIVATE_FLAG)
		return 0;
	vm_lock(vm);
	e = uvm_lookup(vm, va);
	if (e == NULL || !(e->e_flags & (ME_SHARED | ME_SHFILE))) {
		vm_unlock(vm);
		return 0;
	}
	if (!pmap_extract(vm->vm_pmap, trunc_page(va), &pa)) {
		if (uvm_fault(vm, va, 0, 0) != 0 ||
		    !pmap_extract(vm->vm_pmap, trunc_page(va), &pa)) {
			vm_unlock(vm);
			return EFAULT;
		}
	}
	f->ft_pa = trunc_page(pa);
	uvm_page_ref(f->ft_pa);
	vm_unlock(vm);
	f->ft_ps = NULL;
	f->ft_off = trunc_page(pa) | (va & PAGE_MASK);
	return 0;
}

static void
futex_unkey(struct futex *f)
{
	if (f->ft_pa != 0)
		uvm_page_unref(f->ft_pa);
	f->ft_pa = 0;
}

static inline int
futex_is_eq(const struct futex *a, const struct futex *b)
{
	return a->ft_ps == b->ft_ps && a->ft_off == b->ft_off;
}

static int
ts2nsec(const struct timespec *uts, uint64_t *nsp)
{
	struct timespec ts;
	int err;

	if ((err = copyin(uts, &ts, sizeof(ts))) != 0)
		return err;
	if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000)
		return EINVAL;
	*nsp = (uint64_t)ts.tv_sec * 1000000000ULL + ts.tv_nsec;
	if (ts.tv_sec > 100000000)
		*nsp = 100000000ULL * 1000000000ULL;
	return 0;
}

static int
futex_wait(struct proc *p, uint32_t *uaddr, uint32_t val,
    const struct timespec *timeout, int flags)
{
	struct futex f;
	uint64_t nsecs = 0;
	uint32_t cval;
	int err;

	if (timeout != NULL) {
		if ((err = ts2nsec(timeout, &nsecs)) != 0)
			return err;
		if (nsecs == 0)
			return ETIMEDOUT;
	}
	if ((err = futex_key(p, uaddr, flags, &f)) != 0)
		return err;
	rw_enter_write(&ftlock);
	if ((err = copyin(uaddr, &cval, sizeof(cval))) != 0)
		goto out;
	if (cval != val) {
		err = EAGAIN;
		goto out;
	}

	f.ft_proc = p;
	TAILQ_INSERT_TAIL(&futexq, &f, ft_entry);
	err = rwsleep_nsec(&f, &ftlock, PCATCH, "fsleep",
	    nsecs ? nsecs : INFSLP);
	if (f.ft_proc != NULL) {
		/* not woken by FUTEX_WAKE: timeout, signal or spurious */
		TAILQ_REMOVE(&futexq, &f, ft_entry);
		switch (err) {
		case 0:
			err = EINTR;	/* spurious: let userland recheck */
			break;
		case ERESTART:
			err = ECANCELED;
			break;
		case EWOULDBLOCK:
			err = ETIMEDOUT;
			break;
		}
	} else
		err = 0;
out:
	rw_exit_write(&ftlock);
	futex_unkey(&f);
	return err;
}

/* Wake up to n waiters on uaddr, then requeue up to m onto uaddr2. */
static int
futex_wake(struct proc *p, uint32_t *uaddr, uint32_t n, uint32_t *uaddr2,
    uint32_t m, int flags, register_t *retval)
{
	struct futex key, nkey, *f, *nf;
	uint32_t count = 0, m0 = m;
	int err;

	if ((err = futex_key(p, uaddr, flags, &key)) != 0)
		return err;
	if (uaddr2 != NULL && m > 0 &&
	    (err = futex_key(p, uaddr2, flags, &nkey)) != 0) {
		futex_unkey(&key);
		return err;
	}
	rw_enter_write(&ftlock);
	for (f = TAILQ_FIRST(&futexq); f != NULL; f = nf) {
		nf = TAILQ_NEXT(f, ft_entry);
		if (!futex_is_eq(f, &key))
			continue;
		if (count < n) {
			TAILQ_REMOVE(&futexq, f, ft_entry);
			f->ft_proc = NULL;
			wakeup_one(f);
			count++;
		} else if (uaddr2 != NULL && m > 0) {
			f->ft_ps = nkey.ft_ps;
			f->ft_off = nkey.ft_off;
			futex_unkey(f);
			if ((f->ft_pa = nkey.ft_pa) != 0)
				uvm_page_ref(f->ft_pa);
			m--;
		} else
			break;
	}
	rw_exit_write(&ftlock);
	futex_unkey(&key);
	if (uaddr2 != NULL && m0 > 0)
		futex_unkey(&nkey);
	retval[0] = count;
	return 0;
}

int
sys_futex(SYSARGS)
{
	uint32_t *uaddr = (uint32_t *)args[0];
	int op = (int)args[1];
	uint32_t val = (uint32_t)args[2];
	const struct timespec *timeout = (const struct timespec *)args[3];
	uint32_t *g = (uint32_t *)args[4];
	int flags = op & FUTEX_FLAG_MASK;

	switch (op & FUTEX_OP_MASK) {
	case FUTEX_WAIT:
		return futex_wait(p, uaddr, val, timeout, flags);
	case FUTEX_WAKE:
		return futex_wake(p, uaddr, val, NULL, 0, flags, retval);
	case FUTEX_REQUEUE:
		/* the timeout argument carries the requeue count */
		return futex_wake(p, uaddr, val, g, (uint32_t)(uintptr_t)timeout,
		    flags, retval);
	}
	return ENOSYS;
}

/* ---------------- __thrsleep / __thrwakeup ---------------- */

struct tslpentry {
	TAILQ_ENTRY(tslpentry)	 tslp_link;
	long			 tslp_ident;
	struct process		*tslp_ps;
	struct proc		*tslp_p;	/* NULL once woken */
};

static TAILQ_HEAD(, tslpentry) thrsleepq = TAILQ_HEAD_INITIALIZER(thrsleepq);
static struct rwlock thrsleep_lock = RWLOCK_INITIALIZER("thrsleep");

/*
 * __thrsleep(ident, clock_id, abstime, lock, abort): release the
 * _atomic_lock_t at lock (0 is unlocked on arm64) and sleep on ident
 * until __thrwakeup, the absolute deadline, or a signal.
 */
int
sys___thrsleep(SYSARGS)
{
	long ident = (long)args[0];
	int clock_id = (int)args[1];
	const struct timespec *tsp = (const struct timespec *)args[2];
	uint32_t *lock = (uint32_t *)args[3];
	const uint32_t *abortp = (const uint32_t *)args[4];
	struct tslpentry entry;
	uint64_t nsecs = 0, now, when;
	uint32_t unlocked = 0, abort;
	int err;

	if (ident == 0)
		return EINVAL;
	if (tsp != NULL) {
		if ((err = ts2nsec(tsp, &when)) != 0)
			return err;
		now = clock_id == CLOCK_REALTIME ? (uint64_t)nsecrealtime() :
		    nsecuptime();
		if (when <= now) {
			if (lock && (err = copyout(&unlocked, lock,
			    sizeof(unlocked))))
				return err;
			return EWOULDBLOCK;
		}
		nsecs = when - now;
	}
	/*
	 * thrsleep_lock is held to the sleep, so unlocking the user lock
	 * first is safe: a __thrwakeup after it waits for us to be queued.
	 */
	rw_enter_write(&thrsleep_lock);
	if (lock && (err = copyout(&unlocked, lock, sizeof(unlocked))))
		goto out;
	if (abortp != NULL) {
		if ((err = copyin(abortp, &abort, sizeof(abort))) != 0)
			goto out;
		if (abort) {
			err = EINTR;
			goto out;
		}
	}
	entry.tslp_ident = ident;
	entry.tslp_ps = p->p_p;
	entry.tslp_p = p;
	TAILQ_INSERT_TAIL(&thrsleepq, &entry, tslp_link);
	err = rwsleep_nsec(&entry, &thrsleep_lock, PCATCH, "thrsleep",
	    nsecs ? nsecs : INFSLP);
	if (entry.tslp_p != NULL) {
		TAILQ_REMOVE(&thrsleepq, &entry, tslp_link);
		if (err == ERESTART)
			err = ECANCELED;
	} else
		err = 0;
out:
	rw_exit_write(&thrsleep_lock);
	return err;
}

int
sys___thrwakeup(SYSARGS)
{
	long ident = (long)args[0];
	int n = (int)args[1], found = 0;
	struct tslpentry *e, *ne;

	if (ident == 0) {
		retval[0] = EINVAL;
		return 0;
	}
	rw_enter_write(&thrsleep_lock);
	for (e = TAILQ_FIRST(&thrsleepq); e != NULL; e = ne) {
		ne = TAILQ_NEXT(e, tslp_link);
		if (e->tslp_ident != ident ||
		    (ident != -1 && e->tslp_ps != p->p_p))
			continue;
		TAILQ_REMOVE(&thrsleepq, e, tslp_link);
		e->tslp_p = NULL;
		wakeup_one(e);
		if (++found == n && ident != -1)
			break;
	}
	rw_exit_write(&thrsleep_lock);
	retval[0] = found ? 0 : ESRCH;
	return 0;
}

/* ---------------- thread names ---------------- */

/* a thread of p's own process, by id (ps_mtx held) */
static struct proc *
thread_of(struct proc *p, pid_t tid)
{
	struct proc *q;

	MUTEX_ASSERT_LOCKED(&p->p_p->ps_mtx);
	if (tid == 0)
		return p;
	TAILQ_FOREACH(q, &p->p_p->ps_threads, p_thr_link)
		if (q->p_tid == tid)
			return (q->p_flag & P_WEXIT) ? NULL : q;
	return NULL;
}

int
sys_getthrname(SYSARGS)
{
	struct proc *q;
	char name[sizeof(q->p_name)];
	size_t len = (size_t)args[2], n;

	mtx_enter(&p->p_p->ps_mtx);
	q = thread_of(p, (pid_t)args[0]);
	if (q != NULL)
		strlcpy(name, q->p_name, sizeof(name));
	mtx_leave(&p->p_p->ps_mtx);
	if (q == NULL)
		return ESRCH;
	n = strlen(name) + 1;
	if (len < n)
		return ERANGE;
	return copyout(name, (void *)args[1], n);
}

int
sys_setthrname(SYSARGS)
{
	struct proc *q;
	char buf[sizeof(q->p_name)];
	size_t done;
	int err;

	err = copyinstr((void *)args[1], buf, sizeof(buf), &done);
	if (err == ENAMETOOLONG)
		return EINVAL;
	if (err)
		return err;
	mtx_enter(&p->p_p->ps_mtx);
	q = thread_of(p, (pid_t)args[0]);
	if (q != NULL)
		strlcpy(q->p_name, buf, sizeof(q->p_name));
	mtx_leave(&p->p_p->ps_mtx);
	return q == NULL ? ESRCH : 0;
}
