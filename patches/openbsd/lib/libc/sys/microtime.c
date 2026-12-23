/*
 * unoq: the clocks without a system call, in place of OpenBSD's microtime.c.
 *
 * The kernel keeps what its own clock is computed from in a page every
 * process can read (tk_page, sys/kern/kern_time.c).  This does the same
 * arithmetic on it, so a time read here and one from the kernel can be
 * compared: neither ever runs behind the other.
 */
#include <sys/types.h>
#include <sys/timetc.h>
#include <stddef.h>
#include <time.h>

struct unoq_timekeep {		/* as in sys/kern/kern_time.c */
	struct timekeep	tk;	/* tk_version and tk_user, for the callers */
	uint32_t	gen;	/* odd while it changes */
	int		shift;
	uint64_t	mult;	/* counter to ns: * mult >> shift */
	int64_t		base, ref, rate;
};

_Static_assert(offsetof(struct unoq_timekeep, tk.tk_user) == 76 &&
    offsetof(struct unoq_timekeep, gen) == 88, "the kernel has it so");

static inline int64_t
uptime(const struct unoq_timekeep *u)
{
	uint64_t c;

	__asm volatile("isb; mrs %0, cntvct_el0" : "=r" (c) :: "memory");
	return (int64_t)(((unsigned __int128)c * u->mult) >> u->shift);
}

static inline int64_t
realtime(const struct unoq_timekeep *u)
{
	int64_t now, v;
	uint32_t g;

	for (;;) {
		g = __atomic_load_n(&u->gen, __ATOMIC_ACQUIRE);
		if (g & 1)
			continue;
		now = uptime(u);
		v = __atomic_load_n(&u->base, __ATOMIC_RELAXED) + now +
		    (int64_t)(((__int128)(now -
		    __atomic_load_n(&u->ref, __ATOMIC_RELAXED)) *
		    __atomic_load_n(&u->rate, __ATOMIC_RELAXED)) >> 32);
		__atomic_thread_fence(__ATOMIC_ACQUIRE);
		if (__atomic_load_n(&u->gen, __ATOMIC_RELAXED) == g)
			return v;
	}
}

int
_microtime(struct timeval *tvp, struct timekeep *tk)
{
	int64_t ns = realtime((struct unoq_timekeep *)tk);

	tvp->tv_sec = ns / 1000000000LL;
	tvp->tv_usec = ns % 1000000000LL / 1000;
	return 0;
}

int
_nanotime(struct timespec *tsp, struct timekeep *tk)
{
	int64_t ns = realtime((struct unoq_timekeep *)tk);

	tsp->tv_sec = ns / 1000000000LL;
	tsp->tv_nsec = ns % 1000000000LL;
	return 0;
}

int
_nanouptime(struct timespec *tsp, struct timekeep *tk)
{
	int64_t ns = uptime((struct unoq_timekeep *)tk);

	tsp->tv_sec = ns / 1000000000LL;
	tsp->tv_nsec = ns % 1000000000LL;
	return 0;
}

/* no suspend: running all the time it is up */
int
_nanoruntime(struct timespec *tsp, struct timekeep *tk)
{
	return _nanouptime(tsp, tk);
}
