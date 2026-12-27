/*
 * timeout(9): see sys/timeout.h.
 *
 * hardclock (CPU 0, interrupt context) only compares ticks with the
 * earliest deadline and wakes the softclock thread; the thread finds the
 * due timeouts and runs them one at a time; each callback locks what it
 * touches.  The check is
 * level-triggered (every tick until softclock catches up), so a wakeup
 * that races with the thread going to sleep only costs a tick.
 */
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/mutex.h>
#include <sys/timeout.h>
#include <machine/cpu.h>

static struct mutex tmo_mtx = MUTEX_INITIALIZER(IPL_HIGH);
static TAILQ_HEAD(, timeout) tmo_list = TAILQ_HEAD_INITIALIZER(tmo_list);
static volatile uint64_t tmo_next = UINT64_MAX;	/* earliest to_time */
static struct timeout *tmo_running;		/* callback in progress */
static struct proc *softclock_proc;
static int softclock_chan;
static int tmo_barrier_chan;

void
timeout_set_flags(struct timeout *to, void (*fn)(void *), void *arg,
    int kclock, int flags)
{
	to->to_func = fn;
	to->to_arg = arg;
	to->to_kclock = kclock;
	to->to_flags = flags | TIMEOUT_INITIALIZED;
	to->to_time = 0;
}

void
timeout_set(struct timeout *to, void (*fn)(void *), void *arg)
{
	timeout_set_flags(to, fn, arg, KCLOCK_NONE, 0);
}

void
timeout_set_proc(struct timeout *to, void (*fn)(void *), void *arg)
{
	timeout_set_flags(to, fn, arg, KCLOCK_NONE, TIMEOUT_PROC);
}

/* returns 1 if the timeout was not already pending */
int
timeout_add(struct timeout *to, int nticks)
{
	int added = 0;

	KASSERT(to->to_flags & TIMEOUT_INITIALIZED);
	if (nticks < 0)
		nticks = 0;
	mtx_enter(&tmo_mtx);
	/* at least the next tick, as on OpenBSD */
	to->to_time = ticks + (nticks > 0 ? nticks : 1);
	to->to_flags &= ~TIMEOUT_TRIGGERED;
	if (!(to->to_flags & TIMEOUT_ONQUEUE)) {
		TAILQ_INSERT_TAIL(&tmo_list, to, to_list);
		to->to_flags |= TIMEOUT_ONQUEUE;
		added = 1;
	}
	if (to->to_time < tmo_next)
		tmo_next = to->to_time;
	mtx_leave(&tmo_mtx);
	return added;
}

static int
ns_to_ticks(uint64_t ns)
{
	uint64_t t = (ns * hz + 999999999ULL) / 1000000000ULL;

	if (ns > 0 && t == 0)
		t = 1;
	return t > INT32_MAX ? INT32_MAX : (int)t;
}

int
timeout_add_sec(struct timeout *to, int secs)
{
	return timeout_add(to, ns_to_ticks((uint64_t)secs * 1000000000ULL));
}

int
timeout_add_msec(struct timeout *to, uint64_t ms)
{
	return timeout_add(to, ns_to_ticks(ms * 1000000ULL));
}

int
timeout_add_usec(struct timeout *to, uint64_t us)
{
	return timeout_add(to, ns_to_ticks(us * 1000ULL));
}

int
timeout_add_nsec(struct timeout *to, uint64_t ns)
{
	return timeout_add(to, ns_to_ticks(ns));
}

int
timeout_add_tv(struct timeout *to, const struct timeval *tv)
{
	return timeout_add(to, ns_to_ticks((uint64_t)tv->tv_sec *
	    1000000000ULL + (uint64_t)tv->tv_usec * 1000ULL));
}

/* absolute deadline on the uptime clock */
int
timeout_abs_ts(struct timeout *to, const struct timespec *ts)
{
	uint64_t want = (uint64_t)ts->tv_sec * 1000000000ULL + ts->tv_nsec;
	uint64_t now = nsecuptime();

	return timeout_add(to, want > now ? ns_to_ticks(want - now) : 0);
}

int
timeout_del(struct timeout *to)
{
	int removed = 0;

	mtx_enter(&tmo_mtx);
	if (to->to_flags & TIMEOUT_ONQUEUE) {
		TAILQ_REMOVE(&tmo_list, to, to_list);
		to->to_flags &= ~TIMEOUT_ONQUEUE;
		removed = 1;
	}
	to->to_flags &= ~TIMEOUT_TRIGGERED;
	mtx_leave(&tmo_mtx);
	return removed;
}

/* wait until a callback of this timeout that is running now has returned */
void
timeout_barrier(struct timeout *to)
{
	if (curproc == softclock_proc)
		return;		/* called from a timeout: it is done after us */
	mtx_enter(&tmo_mtx);
	while (tmo_running == to)
		msleep(&tmo_barrier_chan, &tmo_mtx, PSWP, "tmobar", 0);
	mtx_leave(&tmo_mtx);
}

int
timeout_del_barrier(struct timeout *to)
{
	int removed = timeout_del(to);

	if (!removed)
		timeout_barrier(to);
	return removed;
}

/* for the hang report: the callback softclock is running, or NULL */
void *
timeout_running_fn(void)
{
	struct timeout *to = tmo_running;

	return to ? (void *)to->to_func : NULL;
}

/* hardclock, CPU 0, interrupt context */
/* The tick softclock is needed at. */
uint64_t
timeout_next(void)
{
	return softclock_proc != NULL ? tmo_next : UINT64_MAX;
}

void
timeout_hardclock_update(void)
{
	if (softclock_proc != NULL && ticks >= tmo_next)
		wakeup(&softclock_chan);
}

static void
softclock_thread(void *arg)
{
	struct timeout *to, *nto;

	(void)arg;
	/* every callback locks what it touches (docs/nogiant.md) */
	mtx_enter(&tmo_mtx);
	for (;;) {
		uint64_t next = UINT64_MAX;

		/* run one due timeout per scan: the list may change meanwhile */
		for (to = TAILQ_FIRST(&tmo_list); to; to = nto) {
			nto = TAILQ_NEXT(to, to_list);
			if (to->to_time <= ticks)
				break;
		}
		if (to != NULL) {
			TAILQ_REMOVE(&tmo_list, to, to_list);
			to->to_flags &= ~TIMEOUT_ONQUEUE;
			to->to_flags |= TIMEOUT_TRIGGERED;
			tmo_running = to;
			mtx_leave(&tmo_mtx);
			to->to_func(to->to_arg);
			mtx_enter(&tmo_mtx);
			tmo_running = NULL;
			wakeup(&tmo_barrier_chan);
			continue;
		}
		TAILQ_FOREACH(to, &tmo_list, to_list)
			if (to->to_time < next)
				next = to->to_time;
		tmo_next = next;
		msleep(&softclock_chan, &tmo_mtx, PSWP, "softclk", 0);
	}
}

void
timeout_startup(void)
{
	softclock_proc = kthread_create(softclock_thread, NULL, "softclock");
}
