/*
 * mutex(9), rwlock(9), refcnt(9) and the interlocked sleeps msleep(9) and
 * rwsleep(9), shaped like OpenBSD's so its network code runs unchanged.
 *
 * Mutexes are spinlocks that mask interrupts (safe from interrupt
 * handlers).  Rwlocks sleep; their state is guarded by their own
 * spinlock.  A waiter goes
 * on the sleep queue before it lets go of that spinlock
 * (sleep_interlocked), so the rw_exit() that will wake it can only run
 * afterwards: no wakeup is lost.
 */
#include <sys/systm.h>
#include <sys/proc.h>
#include <machine/cpu.h>
#include <sys/mutex.h>
#include <sys/rwlock.h>
#include <sys/refcnt.h>
#include <sys/waitstat.h>
#include <sys/witness.h>

/* ---- mutex ---- */

void
_mtx_init(struct mutex *m, int ipl)
{
	(void)ipl;
	m->mtx_lock.locked = 0;
	m->mtx_lock.owner = -1;
	m->mtx_name = NULL;
	m->mtx_caller = NULL;
	m->mtx_wkey = __builtin_return_address(0);
}

/* witness classes: a mutex by name, else init site, else itself */
#define MTX_WKEY(m)	((m)->mtx_name ? (const void *)(m)->mtx_name :	\
			    (m)->mtx_wkey ? (m)->mtx_wkey : (const void *)(m))
#define RW_WKEY(r)	((r)->rwl_name ? (const void *)(r)->rwl_name :	\
			    (const void *)(r))

/*
 * spin_lock() with a report: a mutex is only held for short stretches,
 * so ~1 s of spinning means a lock-order or lost-unlock bug.
 */
void
mtx_enter(struct mutex *m)
{
	struct spinlock *l = &m->mtx_lock;
	uint64_t daif, since = 0;
	unsigned long n = 0;

	daif = intr_disable();
	KASSERT(!spin_held_here(l));	/* not recursive */
	while (__atomic_exchange_n(&l->locked, 1, __ATOMIC_ACQUIRE)) {
		if (since == 0)
			since = READ_SPECIALREG(cntvct_el0);
		while (l->locked) {
			__asm volatile("yield");
			if (++n == (1UL << 28))
				printf("mtx: cpu%d spins on %p from %p; held by "
				    "cpu%d, taken at %p\n", cpu_number(), m,
				    __builtin_return_address(0), l->owner,
				    m->mtx_caller);
		}
	}
	l->saved_daif = daif;
	l->owner = cpu_number();
	if (since != 0)
		waitstat_lock(WS_MUTEX, __builtin_return_address(0), since);
	m->mtx_caller = __builtin_return_address(0);
	WITNESS_ACQ(WIT_MUTEX, MTX_WKEY(m), m->mtx_name, 0);
}

int
mtx_enter_try(struct mutex *m)
{
	if (!spin_trylock(&m->mtx_lock))
		return 0;
	m->mtx_caller = __builtin_return_address(0);
	WITNESS_ACQ(WIT_MUTEX, MTX_WKEY(m), m->mtx_name, 1);
	return 1;
}

void
mtx_leave(struct mutex *m)
{
	KASSERT(spin_held_here(&m->mtx_lock));
	WITNESS_REL(WIT_MUTEX, MTX_WKEY(m));
	spin_unlock(&m->mtx_lock);
}

/*
 * Interlock release for msleep: we hold sched_lock, so the interrupt mask
 * mtx_enter saved must only come back after the sleep (sched_lock is
 * released first).  Drop the lock word, hand the mask to the sleeper.
 */
static uint64_t
mtx_release_for_sleep(void *arg)
{
	struct spinlock *l = &((struct mutex *)arg)->mtx_lock;
	uint64_t daif = l->saved_daif;

	l->owner = -1;
	__atomic_store_n(&l->locked, 0, __ATOMIC_RELEASE);
	return daif;
}

int
msleep(const volatile void *chan, struct mutex *m, int pri, const char *wmesg,
    int timo)
{
	int err;

	KASSERT(mtx_owned(m));
	WITNESS_REL(WIT_MUTEX, MTX_WKEY(m));	/* let go for the sleep */
	err = sleep_interlocked(chan, pri, wmesg, timo, mtx_release_for_sleep,
	    m);
	if (!(pri & PNORELOCK))
		mtx_enter(m);
	return err;
}

static int
nsec_to_ticks(uint64_t nsec)
{
	uint64_t t;

	if (nsec == INFSLP)
		return 0;
	t = (nsec * hz + 999999999ULL) / 1000000000ULL;
	if (t == 0)
		t = 1;
	return t > 0x7fffffff ? 0 : (int)t;
}

int
msleep_nsec(const volatile void *chan, struct mutex *m, int pri,
    const char *wmesg, uint64_t nsec)
{
	return msleep(chan, m, pri, wmesg, nsec_to_ticks(nsec));
}

/* msleep until the absolute time deadline (nsecuptime), as tsleep_until */
int
msleep_until(const volatile void *chan, struct mutex *m, int pri,
    const char *wmesg, uint64_t deadline)
{
	uint64_t now = nsecuptime();
	int err;

	if (deadline <= now) {
		if (pri & PNORELOCK)
			mtx_leave(m);
		return EWOULDBLOCK;
	}
	curproc->p_sleepns_req = deadline;
	/* the tick timeout stays as a backstop, one tick past the deadline */
	err = msleep_nsec(chan, m, pri, wmesg, deadline - now + tick_nsec);
	curproc->p_sleepns_req = 0;
	return err;
}

/* ---- rwlock ---- */

void
_rw_init_flags(struct rwlock *rwl, const char *name, int flags, void *type)
{
	(void)flags; (void)type;
	rwl->rwl_spin.locked = 0;
	rwl->rwl_spin.owner = -1;
	rwl->rwl_owner = NULL;
	rwl->rwl_readers = 0;
	rwl->rwl_waiters = 0;
	rwl->rwl_name = name;
}

static uint64_t
rw_spin_release(void *arg)
{
	struct spinlock *l = arg;
	uint64_t daif = l->saved_daif;

	l->owner = -1;
	__atomic_store_n(&l->locked, 0, __ATOMIC_RELEASE);
	return daif;
}

int
rw_enter(struct rwlock *rwl, int flags)
{
	struct proc *p = curproc;
	int op = flags & RW_OPMASK, err, wake;
	uint64_t since;

	spin_lock(&rwl->rwl_spin);
	for (;;) {
		switch (op) {
		case RW_WRITE:
			if (rwl->rwl_owner == p) {
				spin_unlock(&rwl->rwl_spin);
				if (flags & RW_RECURSEFAIL)
					return EDEADLK;
				panic("rw_enter: %s locked against myself",
				    rwl->rwl_name ? rwl->rwl_name : "rwlock");
			}
			if (rwl->rwl_owner == NULL && rwl->rwl_readers == 0) {
				rwl->rwl_owner = p;
				spin_unlock(&rwl->rwl_spin);
				WITNESS_ACQ(WIT_RWLOCK, RW_WKEY(rwl),
				    rwl->rwl_name, (flags & RW_NOSLEEP) != 0);
				return 0;
			}
			break;
		case RW_READ:
			if (rwl->rwl_owner == p) {
				spin_unlock(&rwl->rwl_spin);
				panic("rw_enter: %s read while write-locked",
				    rwl->rwl_name ? rwl->rwl_name : "rwlock");
			}
			if (rwl->rwl_owner == NULL) {
				rwl->rwl_readers++;
				spin_unlock(&rwl->rwl_spin);
				WITNESS_ACQ(WIT_RWLOCK, RW_WKEY(rwl),
				    rwl->rwl_name, (flags & RW_NOSLEEP) != 0);
				return 0;
			}
			break;
		case RW_DOWNGRADE:
			KASSERT(rwl->rwl_owner == p);
			rwl->rwl_owner = NULL;
			rwl->rwl_readers = 1;
			wake = rwl->rwl_waiters != 0;
			spin_unlock(&rwl->rwl_spin);
			if (wake)
				wakeup(rwl);
			return 0;
		case RW_UPGRADE:
			KASSERT(rwl->rwl_owner == NULL && rwl->rwl_readers > 0);
			if (rwl->rwl_readers != 1) {
				spin_unlock(&rwl->rwl_spin);
				return EBUSY;
			}
			rwl->rwl_readers = 0;
			rwl->rwl_owner = p;
			spin_unlock(&rwl->rwl_spin);
			return 0;
		default:
			spin_unlock(&rwl->rwl_spin);
			panic("rw_enter: bad flags %#x", flags);
		}
		if (flags & RW_NOSLEEP) {
			spin_unlock(&rwl->rwl_spin);
			return EBUSY;
		}
		rwl->rwl_waiters++;
		since = READ_SPECIALREG(cntvct_el0);
		err = sleep_interlocked(rwl, (flags & RW_INTR) ? PCATCH : 0,
		    rwl->rwl_name ? rwl->rwl_name : "rwlock", 0,
		    rw_spin_release, &rwl->rwl_spin);
		spin_lock(&rwl->rwl_spin);
		rwl->rwl_waiters--;
		waitstat_lock(WS_RWLOCK, rwl->rwl_name ? rwl->rwl_name :
		    "rwlock", since);
		if (err || (flags & RW_SLEEPFAIL)) {
			spin_unlock(&rwl->rwl_spin);
			return err ? err : EAGAIN;
		}
	}
}

void
rw_exit(struct rwlock *rwl)
{
	int wake;

	spin_lock(&rwl->rwl_spin);
	if (rwl->rwl_owner == curproc)
		rwl->rwl_owner = NULL;
	else {
		KASSERT(rwl->rwl_owner == NULL && rwl->rwl_readers > 0);
		rwl->rwl_readers--;
	}
	wake = rwl->rwl_waiters && rwl->rwl_owner == NULL &&
	    rwl->rwl_readers == 0;
	spin_unlock(&rwl->rwl_spin);
	WITNESS_REL(WIT_RWLOCK, RW_WKEY(rwl));
	if (wake)
		wakeup(rwl);
}

void rw_enter_read(struct rwlock *rwl)  { rw_enter(rwl, RW_READ); }
void rw_enter_write(struct rwlock *rwl) { rw_enter(rwl, RW_WRITE); }
void rw_exit_read(struct rwlock *rwl)   { rw_exit(rwl); }
void rw_exit_write(struct rwlock *rwl)  { rw_exit(rwl); }

int
rw_status(struct rwlock *rwl)
{
	if (rwl->rwl_owner == curproc)
		return RW_WRITE;
	if (rwl->rwl_owner != NULL)
		return RW_WRITE_OTHER;
	if (rwl->rwl_readers)
		return RW_READ;
	return 0;
}

void rw_assert_wrlock(struct rwlock *rwl)  { KASSERT(rw_status(rwl) == RW_WRITE); }
void rw_assert_rdlock(struct rwlock *rwl)  { KASSERT(rw_status(rwl) == RW_READ); }
void rw_assert_unlocked(struct rwlock *rwl) { KASSERT(rw_status(rwl) != RW_WRITE); }
void
rw_assert_anylock(struct rwlock *rwl)
{
	int st = rw_status(rwl);
	KASSERT(st == RW_WRITE || st == RW_READ);
}

/*
 * Interlock release for rwsleep.  rwsleep takes rwl_spin first (the same
 * order as rw_enter: rwl_spin -> sched_lock); this runs with both held
 * on the normal path (wake directly), or only rwl_spin when a signal was
 * already pending.  Returns the interrupt mask spin_lock saved.
 */
static uint64_t
rw_release_for_sleep(void *arg)
{
	struct rwlock *rwl = arg;
	int wake;

	if (rwl->rwl_owner == curproc)
		rwl->rwl_owner = NULL;
	else {
		KASSERT(rwl->rwl_owner == NULL && rwl->rwl_readers > 0);
		rwl->rwl_readers--;
	}
	wake = rwl->rwl_waiters && rwl->rwl_owner == NULL &&
	    rwl->rwl_readers == 0;
	if (wake && sched_lock_held())
		wakeup_locked(rwl);
	else if (wake)
		wakeup(rwl);	/* signalled path: sched_lock not held */
	return rw_spin_release(&rwl->rwl_spin);
}

int
rwsleep(const volatile void *chan, struct rwlock *rwl, int pri,
    const char *wmesg, int timo)
{
	int st = rw_status(rwl), err;

	KASSERT(st == RW_WRITE || st == RW_READ);
	WITNESS_REL(WIT_RWLOCK, RW_WKEY(rwl));	/* let go for the sleep */
	spin_lock(&rwl->rwl_spin);
	err = sleep_interlocked(chan, pri, wmesg, timo, rw_release_for_sleep,
	    rwl);
	if (!(pri & PNORELOCK))
		rw_enter(rwl, st);
	return err;
}

int
rwsleep_nsec(const volatile void *chan, struct rwlock *rwl, int pri,
    const char *wmesg, uint64_t nsec)
{
	return rwsleep(chan, rwl, pri, wmesg, nsec_to_ticks(nsec));
}

/* ---- refcnt ---- */

void
refcnt_init(struct refcnt *r)
{
	r->r_refs = 1;
	r->r_traceidx = 0;
}

void
refcnt_init_trace(struct refcnt *r, int idx)
{
	refcnt_init(r);
	r->r_traceidx = idx;
}

void
refcnt_take(struct refcnt *r)
{
	unsigned int old = __atomic_fetch_add(&r->r_refs, 1, __ATOMIC_RELAXED);
	KASSERT(old != 0);
	KASSERT(old != ~0U);
}

int
refcnt_rele(struct refcnt *r)
{
	unsigned int old = __atomic_fetch_sub(&r->r_refs, 1, __ATOMIC_ACQ_REL);
	KASSERT(old != 0);
	return old == 1;
}

void
refcnt_rele_wake(struct refcnt *r)
{
	if (refcnt_rele(r))
		wakeup(r);
}

/*
 * Drop the caller's reference and wait until all others are gone.  The
 * releasers run on other CPUs, so re-check every tick as well.
 */
void
refcnt_finalize(struct refcnt *r, const char *wmesg)
{
	if (refcnt_rele(r))
		return;
	while (__atomic_load_n(&r->r_refs, __ATOMIC_ACQUIRE) > 0)
		tsleep(r, PWAIT, wmesg, 1);
}

int
refcnt_shared(struct refcnt *r)
{
	return __atomic_load_n(&r->r_refs, __ATOMIC_RELAXED) > 1;
}

unsigned int
refcnt_read(const struct refcnt *r)
{
	return __atomic_load_n(&r->r_refs, __ATOMIC_RELAXED);
}
