/* Clocks, sleeping, interval timers, the clock interrupt. */
#include <sys/systm.h>
#include <sys/kprof.h>
#include <sys/timeout.h>
#include <sys/proc.h>
#include <sys/pledge.h>
#include <sys/syslimits.h>
#include <sys/time.h>
#include <sys/resource.h>
#include <sys/lock.h>
#include <sys/rwlock.h>
#include <machine/cpu.h>
#include <machine/frame.h>
#include <machine/cpufunc.h>
#include <uvm/uvm_extern.h>

#define SYSARGS	struct proc *p, uint64_t *args, register_t *retval

/*
 * Realtime = uptime + base + (uptime - ref) * rate / 2^32.  The rate is
 * what adjfreq(2) asks for plus, while adjtime(2) has something left to
 * do, the slewing: the clock runs a little faster or slower, but never
 * jumps and never goes back.  hardclock on CPU 0 moves base and ref on
 * once a second.
 *
 * Readers take no lock: gen is odd while clk changes, and they try again
 * if it was, or if it moved.  Writers hold clk_mtx.
 */
static struct {
	uint32_t	gen;
	int64_t		base;		/* realtime at uptime 0, as of ref */
	int64_t		ref;		/* uptime, ns */
	int64_t		rate;		/* freq + slew */
	int64_t		freq, slew;	/* ns per ns, << 32 */
	int64_t		left;		/* adjtime: still to go, ns */
} clk;
/*
 * The same for programs, at SIGCODE_VA + SIGCODE_TK, read-only to them:
 * libc computes the clocks from it without a system call, with the very
 * arithmetic of clk_read() and nsecuptime()
 * (patches/openbsd/lib/libc/sys/microtime.c, which has this struct too).
 */
struct unoq_timekeep {
	/* where OpenBSD's struct timekeep has these two */
	uint32_t	version;
	uint8_t		unused1[72];
	int		user;		/* 1: the ARM counter */
	uint8_t		unused2[8];
	uint32_t	gen;
	int		shift;
	uint64_t	mult;
	int64_t		base, ref, rate;
} *tk_page;
_Static_assert(offsetof(struct unoq_timekeep, user) == 76 &&
    offsetof(struct unoq_timekeep, gen) == 88, "libc has it so");
extern uint64_t	cnt_mult;
extern int	cnt_shift;

static struct mutex clk_mtx = MUTEX_INITIALIZER_FLAGS(IPL_HIGH, "clock", 0);

#define NSEC		1000000000LL
#define SLEW_MAX	5000000LL	/* ns per second, as OpenBSD */
#define PER_SEC(x)	((int64_t)(((__int128)(x) << 32) / NSEC))
void		(*clock_set_hook)(time_t);	/* RTC told about settimeofday */
static uint64_t	next_alarm;		/* tick of the earliest ITIMER_REAL */
static int	alarm_chan;
uint64_t	autoreboot_tick;	/* reset at this tick (0 = off) */

void	rnd_tick(void);
void	dwc3_tick(void);
void	qcgeni_tick(void);
void	qcwdt_pet(void);
void	led_tick(void);

static void
kt_nanouptime(struct timespec *ts)
{
	uint64_t ns = nsecuptime();
	ts->tv_sec = ns / 1000000000ULL;
	ts->tv_nsec = ns % 1000000000ULL;
}

static inline int64_t
clk_scale(int64_t ns, int64_t rate)
{
	return (int64_t)(((__int128)ns * rate) >> 32);
}

/*
 * The wall clock, ns since 1970.  One look at the uptime: adding up
 * nsecuptime() and nsecboottime() instead would let the clock step back
 * when the caller is interrupted between the two while it is slewed.
 */
static int64_t
clk_read(int64_t *up)
{
	int64_t now, v;
	uint32_t g;

	for (;;) {
		g = __atomic_load_n(&clk.gen, __ATOMIC_ACQUIRE);
		if (!(g & 1)) {
			now = (int64_t)nsecuptime();
			v = __atomic_load_n(&clk.base, __ATOMIC_RELAXED) +
			    clk_scale(now -
			    __atomic_load_n(&clk.ref, __ATOMIC_RELAXED),
			    __atomic_load_n(&clk.rate, __ATOMIC_RELAXED));
			__atomic_thread_fence(__ATOMIC_ACQUIRE);
			if (__atomic_load_n(&clk.gen, __ATOMIC_RELAXED) == g) {
				*up = now;
				return v + now;
			}
		}
		__asm volatile("yield");
	}
}

int64_t
nsecrealtime(void)
{
	int64_t up;

	return clk_read(&up);
}

/* realtime at uptime 0, as things stand */
int64_t
nsecboottime(void)
{
	int64_t up, now = clk_read(&up);

	return now - up;
}

/* clk as programs see it; clk_mtx held */
static void
tk_update(void)
{
	struct unoq_timekeep *u = tk_page;

	if (u == NULL)
		return;
	__atomic_store_n(&u->gen, u->gen + 1, __ATOMIC_RELAXED);
	__atomic_thread_fence(__ATOMIC_RELEASE);
	u->shift = cnt_shift;
	u->mult = cnt_mult;
	__atomic_store_n(&u->base, clk.base, __ATOMIC_RELAXED);
	__atomic_store_n(&u->ref, clk.ref, __ATOMIC_RELAXED);
	__atomic_store_n(&u->rate, clk.rate, __ATOMIC_RELAXED);
	__atomic_store_n(&u->gen, u->gen + 1, __ATOMIC_RELEASE);
	/* the counter's numbers are there: programs may start using it */
	u->version = 0x756e6f71;
	__atomic_store_n(&u->user, cnt_mult != 0, __ATOMIC_RELEASE);
}

/* bring clk up to now and work out the rate from here on; clk_mtx held */
static void
clk_update(const int64_t *newbase)
{
	int64_t now = (int64_t)nsecuptime(), dt = now - clk.ref, step;

	__atomic_store_n(&clk.gen, clk.gen + 1, __ATOMIC_RELAXED);
	__atomic_thread_fence(__ATOMIC_RELEASE);
	if (newbase != NULL) {
		clk.base = *newbase;
		clk.left = 0;
	} else {
		clk.base += clk_scale(dt, clk.rate);
		clk.left -= clk_scale(dt, clk.slew);
	}
	clk.ref = now;
	step = clk.left;
	if (step > SLEW_MAX)
		step = SLEW_MAX;
	else if (step < -SLEW_MAX)
		step = -SLEW_MAX;
	clk.slew = PER_SEC(step);
	clk.rate = clk.freq + clk.slew;
	__atomic_store_n(&clk.gen, clk.gen + 1, __ATOMIC_RELEASE);
	tk_update();
}

void
tk_init(void *va)
{
	tk_page = va;
	mtx_enter(&clk_mtx);
	tk_update();
	mtx_leave(&clk_mtx);
}

/* the RTC at boot, settimeofday */
static void
boottime_set(int64_t ns)
{
	mtx_enter(&clk_mtx);
	clk_update(&ns);
	mtx_leave(&clk_mtx);
}

int
sys_adjtime(SYSARGS)
{
	struct timeval tv;
	int64_t left, delta = 0;
	int err;

	if ((err = pledge_adjtime(p, (void *)args[0])) != 0)
		return err;
	if (args[0]) {
		if ((err = suser(p)) != 0)
			return err;
		if ((err = copyin((void *)args[0], &tv, sizeof(tv))) != 0)
			return err;
		/* a year is plenty, and does not overflow */
		if (tv.tv_sec < -31536000 || tv.tv_sec > 31536000 ||
		    tv.tv_usec <= -1000000 || tv.tv_usec >= 1000000)
			return EINVAL;
		delta = tv.tv_sec * NSEC + tv.tv_usec * 1000LL;
	}
	mtx_enter(&clk_mtx);
	clk_update(NULL);
	left = clk.left;
	if (args[0]) {
		clk.left = delta;
		clk_update(NULL);	/* starts it now */
	}
	mtx_leave(&clk_mtx);
	if (args[1]) {
		left -= left % 1000;	/* a few ns over are not -1 us */
		tv.tv_sec = left / NSEC;
		tv.tv_usec = (left % NSEC) / 1000;
		if (tv.tv_usec < 0) {
			tv.tv_sec--;
			tv.tv_usec += 1000000;
		}
		return copyout(&tv, (void *)args[1], sizeof(tv));
	}
	return 0;
}

/* ns per second, << 32 */
int
sys_adjfreq(SYSARGS)
{
	int64_t f = 0, old;
	int err;

	if (args[0]) {
		if ((err = suser(p)) != 0)
			return err;
		if ((err = copyin((void *)args[0], &f, sizeof(f))) != 0)
			return err;
		if (f < -(SLEW_MAX << 32) || f > SLEW_MAX << 32)
			return EINVAL;
	}
	mtx_enter(&clk_mtx);
	old = clk.freq * NSEC;
	if (args[0]) {
		clk.freq = f / NSEC;
		clk_update(NULL);
	}
	mtx_leave(&clk_mtx);
	return args[1] ? copyout(&old, (void *)args[1], sizeof(old)) : 0;
}

static void
kt_nanotime(struct timespec *ts)
{
	int64_t ns = nsecrealtime();

	ts->tv_sec = ns / 1000000000LL;
	ts->tv_nsec = ns % 1000000000LL;
}

/*
 * The tick that starts the next second.  An idle CPU 0 skips ticks, so
 * nothing may wait for one with a certain number.
 */
static uint64_t	next_second;
int		tick_second;	/* this tick is the first of a second */

/* The next tick hardclock has something to do in, if nothing runs until then */
uint64_t
hardclock_next(void)
{
	uint64_t timeout_next(void), next = next_second, t = timeout_next();
	int dwc3_tick_busy(void), qcgeni_tick_busy(void);

	if (dwc3_tick_busy() || qcgeni_tick_busy())
		return 0;		/* they push their output on in ticks */
	if (t < next)
		next = t;
	if (next_alarm && next_alarm < next)
		next = next_alarm;
	if (autoreboot_tick && autoreboot_tick < next)
		next = autoreboot_tick;
	return next;
}

/* Clock interrupt (every CPU). */
void
hardclock(struct trapframe *tf)
{
	struct proc *p = curproc;
	struct cpu_info *ci = curcpu();
	int cp;

	/* kern.cpustats: user, nice, sys, spin, intr, idle (OpenBSD order) */
	if (p == NULL || p == ci->ci_idleproc)
		cp = 5;
	else if (TRAPF_USERMODE(tf))
		cp = p->p_p->ps_nice > NZERO ? 1 : 0;
	else if (ci->ci_idepth > 1)
		cp = 4;		/* the tick interrupted another handler */
	else
		cp = 2;
	ci->ci_cp_time[cp]++;

	if (p && !(p->p_flag & P_SYSTEM)) {
		/* the process total is shared by threads on other CPUs */
		if (TRAPF_USERMODE(tf)) {
			p->p_uticks++;
			__atomic_fetch_add(&p->p_p->ps_uticks, 1,
			    __ATOMIC_RELAXED);
		} else {
			p->p_sticks++;
			__atomic_fetch_add(&p->p_p->ps_sticks, 1,
			    __ATOMIC_RELAXED);
		}
	}
	kprof_tick(tf);
	sched_tick();
	{
		void stall_tick(int);
		stall_tick(TRAPF_USERMODE(tf));
	}
	if (cpu_number() == 0) {
		void sched_loadtick(void);
		tick_second = ticks >= next_second;
		if (tick_second)
			next_second = (ticks / hz + 1) * hz;
		sched_loadtick();
		rnd_tick();
		dwc3_tick();
		qcgeni_tick();
		{
			void stall_watch(void);
			stall_watch();
		}
		if (tick_second) {
			qcwdt_pet();
			led_tick();
			mtx_enter(&clk_mtx);
			clk_update(NULL);
			mtx_leave(&clk_mtx);
		}
		/* in the tick, so it fires even if threads never run again */
		if (autoreboot_tick && ticks >= autoreboot_tick) {
			extern unsigned agtimer_virt_irqs, agtimer_phys_irqs,
			    agtimer_soft_ticks;
			void gic_dump(void);
			printf("\nautoreboot: %llu s elapsed, resetting\n",
			    autoreboot_tick / hz);
			printf("ticks: virt irq %u, phys irq %u, polled %u\n",
			    agtimer_virt_irqs, agtimer_phys_irqs,
			    agtimer_soft_ticks);
			gic_dump();
			cpu_reset();
		}
		if (next_alarm && ticks >= next_alarm)
			wakeup(&alarm_chan);
		timeout_hardclock_update();
	}
}

static uint64_t
tv2ticks(const struct timeval *tv)
{
	uint64_t t = tv->tv_sec * (uint64_t)hz +
	    (tv->tv_usec * (uint64_t)hz + 999999) / 1000000;
	return t ? t : (tv->tv_usec ? 1 : 0);
}

/*
 * ps_itimer/ps_alarm_tick: the process's ps_mtx.  next_alarm: written
 * under proctree_mtx, read by hardclock as a hint (a stale value costs
 * one early or late alarmd pass).
 */
static void
recompute_next(void)
{
	struct process *p;
	uint64_t n = 0;

	PROCTREE_ASSERT();
	LIST_FOREACH(p, &allprocess, ps_list)
		if (p->ps_alarm_tick && (n == 0 || p->ps_alarm_tick < n))
			n = p->ps_alarm_tick;
	next_alarm = n;
}

static void
alarmd(void *arg)
{
	struct process *p;

	for (;;) {
		PROCTREE_LOCK();
		LIST_FOREACH(p, &allprocess, ps_list) {
			int fire = 0;

			if (!p->ps_alarm_tick || p->ps_alarm_tick > ticks)
				continue;
			mtx_enter(&p->ps_mtx);
			if (p->ps_alarm_tick && p->ps_alarm_tick <= ticks) {
				uint64_t iv = tv2ticks(&p->ps_itimer.it_interval);
				fire = 1;
				if (iv)
					p->ps_alarm_tick = ticks + iv;
				else {
					p->ps_alarm_tick = 0;
					timerclear(&p->ps_itimer.it_value);
				}
			}
			mtx_leave(&p->ps_mtx);
			if (fire)
				prsignal(p, SIGALRM);	/* takes ps_mtx itself */
		}
		recompute_next();
		/* no wakeup is lost: hardclock keeps waking while due */
		msleep_nsec(&alarm_chan, &proctree_mtx, PNORELOCK, "alarm",
		    INFSLP);
	}
}

void
time_init(void)
{
	kthread_create(alarmd, NULL, "alarmd");
}

int
sys_clock_gettime(SYSARGS)
{
	struct timespec ts;

	switch ((int)args[0]) {
	case CLOCK_REALTIME:
		kt_nanotime(&ts);
		break;
	case CLOCK_MONOTONIC:
	case CLOCK_UPTIME:
	case CLOCK_BOOTTIME:
		kt_nanouptime(&ts);
		break;
	case CLOCK_PROCESS_CPUTIME_ID:
	case CLOCK_THREAD_CPUTIME_ID: {
		uint64_t t = (int)args[0] == CLOCK_THREAD_CPUTIME_ID ?
		    p->p_uticks + p->p_sticks :
		    p->p_p->ps_uticks + p->p_p->ps_sticks;
		ts.tv_sec = t / hz;
		ts.tv_nsec = (t % hz) * (1000000000 / hz);
		break;
	}
	default:
		return EINVAL;
	}
	return copyout(&ts, (void *)args[1], sizeof(ts));
}

int
sys_clock_getres(SYSARGS)
{
	struct timespec ts = { 0, 1 };

	if ((int)args[0] == CLOCK_PROCESS_CPUTIME_ID ||
	    (int)args[0] == CLOCK_THREAD_CPUTIME_ID)
		ts.tv_nsec = 1000000000 / hz;
	if (args[1])
		return copyout(&ts, (void *)args[1], sizeof(ts));
	return 0;
}

/* the boot time and the RTC's offset change together */
static struct rwlock settime_lock = RWLOCK_INITIALIZER("settime");

static int
kt_settime(struct proc *p, const struct timespec *ts)
{
	int err;

	if ((err = suser(p)) != 0)
		return err;
	/* before 1970 or past the year 2255 does not fit clk.base */
	if (ts->tv_sec < 0 || ts->tv_sec > 9000000000LL ||
	    ts->tv_nsec < 0 || ts->tv_nsec >= 1000000000)
		return EINVAL;
	rw_enter_write(&settime_lock);
	boottime_set(ts->tv_sec * 1000000000LL + ts->tv_nsec -
	    (int64_t)nsecuptime());
	if (clock_set_hook)	/* a read-only RTC keeps its offset */
		clock_set_hook(ts->tv_sec);
	rw_exit_write(&settime_lock);
	return 0;
}

int
sys_clock_settime(SYSARGS)
{
	struct timespec ts;
	int err;

	if ((int)args[0] != CLOCK_REALTIME)
		return EINVAL;
	if ((err = copyin((void *)args[1], &ts, sizeof(ts))) != 0)
		return err;
	return kt_settime(p, &ts);
}

int
sys_gettimeofday(SYSARGS)
{
	struct timespec ts;
	struct timeval tv;
	struct timezone tz = { 0, 0 };
	int err = 0;

	kt_nanotime(&ts);
	tv.tv_sec = ts.tv_sec;
	tv.tv_usec = ts.tv_nsec / 1000;
	if (args[0])
		err = copyout(&tv, (void *)args[0], sizeof(tv));
	if (!err && args[1])
		err = copyout(&tz, (void *)args[1], sizeof(tz));
	return err;
}

int
sys_settimeofday(SYSARGS)
{
	struct timeval tv;
	struct timespec ts;
	int err;

	if (args[0] == 0)
		return 0;
	if ((err = copyin((void *)args[0], &tv, sizeof(tv))) != 0)
		return err;
	ts.tv_sec = tv.tv_sec;
	ts.tv_nsec = tv.tv_usec * 1000;
	return kt_settime(p, &ts);
}

int
sys_nanosleep(SYSARGS)
{
	struct timespec ts, rem;
	uint64_t start, end, now;
	int err;

	if ((err = copyin((void *)args[0], &ts, sizeof(ts))) != 0)
		return err;
	if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000)
		return EINVAL;
	start = nsecuptime();
	end = start + ts.tv_sec * 1000000000ULL + ts.tv_nsec;
	for (;;) {
		now = nsecuptime();
		if (now >= end) {
			err = 0;
			break;
		}
		err = tsleep_until(&p->p_sleepend, PCATCH, "nanoslp", end);
		if (err == EWOULDBLOCK)
			continue;
		if (err)
			break;
	}
	if (err == ERESTART)
		err = EINTR;
	if (err == EINTR && args[1]) {
		now = nsecuptime();
		uint64_t left = end > now ? end - now : 0;
		rem.tv_sec = left / 1000000000ULL;
		rem.tv_nsec = left % 1000000000ULL;
		copyout(&rem, (void *)args[1], sizeof(rem));
	}
	return err;
}

/* ps_mtx held */
static void
itimer_get(struct proc *p, struct itimerval *itv)
{
	MUTEX_ASSERT_LOCKED(&p->p_p->ps_mtx);
	*itv = p->p_p->ps_itimer;
	if (p->p_p->ps_alarm_tick) {
		uint64_t left = p->p_p->ps_alarm_tick > ticks ?
		    p->p_p->ps_alarm_tick - ticks : 1;
		itv->it_value.tv_sec = left / hz;
		itv->it_value.tv_usec = (left % hz) * (1000000 / hz);
	} else
		timerclear(&itv->it_value);
}

int
sys_getitimer(SYSARGS)
{
	struct itimerval itv;

	if ((int)args[0] != ITIMER_REAL) {
		memset(&itv, 0, sizeof(itv));
	} else {
		mtx_enter(&p->p_p->ps_mtx);
		itimer_get(p, &itv);
		mtx_leave(&p->p_p->ps_mtx);
	}
	return copyout(&itv, (void *)args[1], sizeof(itv));
}

int
sys_setitimer(SYSARGS)
{
	struct itimerval itv, old;
	int err;

	if ((int)args[0] < 0 || (int)args[0] > ITIMER_PROF)
		return EINVAL;
	if ((int)args[0] != ITIMER_REAL) {
		/* virtual/prof timers are accepted but never fire */
		if (args[2]) {
			memset(&old, 0, sizeof(old));
			return copyout(&old, (void *)args[2], sizeof(old));
		}
		return 0;
	}
	if (args[1]) {
		if ((err = copyin((void *)args[1], &itv, sizeof(itv))) != 0)
			return err;
		if (itv.it_value.tv_usec < 0 || itv.it_value.tv_usec >= 1000000 ||
		    itv.it_interval.tv_usec < 0 ||
		    itv.it_interval.tv_usec >= 1000000)
			return EINVAL;
	}
	PROCTREE_LOCK();	/* for next_alarm */
	mtx_enter(&p->p_p->ps_mtx);
	itimer_get(p, &old);
	if (args[1]) {
		p->p_p->ps_itimer = itv;
		if (timerisset(&itv.it_value)) {
			p->p_p->ps_alarm_tick = ticks + tv2ticks(&itv.it_value);
			if (next_alarm == 0 || p->p_p->ps_alarm_tick < next_alarm)
				next_alarm = p->p_p->ps_alarm_tick;
		} else
			p->p_p->ps_alarm_tick = 0;
	}
	mtx_leave(&p->p_p->ps_mtx);
	PROCTREE_UNLOCK();
	if (args[2])
		return copyout(&old, (void *)args[2], sizeof(old));
	return 0;
}

/* ---- resources ---- */

/*
 * A limit is two words that change together, and raising rlim_max is
 * checked against the current one: both under ps_mtx.  Kernel readers
 * of a single rlim_cur word need no lock.
 */
int
proc_setrlimit(struct proc *p, int r, const struct rlimit *rl)
{
	struct process *pr = p->p_p;
	int err = 0;

	if (rl->rlim_cur > rl->rlim_max)
		return EINVAL;
	mtx_enter(&pr->ps_mtx);
	if (rl->rlim_max > pr->ps_rlimit[r].rlim_max && suser(p))
		err = EPERM;
	else
		pr->ps_rlimit[r] = *rl;
	mtx_leave(&pr->ps_mtx);
	return err;
}

int
sys_getrlimit(SYSARGS)
{
	int r = (int)args[0];
	struct rlimit rl;

	if (r < 0 || r >= RLIM_NLIMITS)
		return EINVAL;
	mtx_enter(&p->p_p->ps_mtx);
	rl = p->p_p->ps_rlimit[r];
	mtx_leave(&p->p_p->ps_mtx);
	return copyout(&rl, (void *)args[1], sizeof(rl));
}

int
sys_setrlimit(SYSARGS)
{
	int r = (int)args[0], err;
	struct rlimit rl;

	if (r < 0 || r >= RLIM_NLIMITS)
		return EINVAL;
	if ((err = copyin((void *)args[1], &rl, sizeof(rl))) != 0)
		return err;
	return proc_setrlimit(p, r, &rl);
}

void
rucnt_fill(const struct rucnt *c, struct rusage *ru)
{
	ru->ru_nvcsw = c->nvcsw;
	ru->ru_nivcsw = c->nivcsw;
	ru->ru_minflt = c->nflt;
}

struct ownusage
own_usage(const struct process *pr)
{
	return (struct ownusage){ pr->ps_uticks, pr->ps_sticks, pr->ps_ru };
}

/* pr is gone: what it (own) and its children used is its parent's children's */
void
child_usage(struct process *parent, const struct process *pr,
    const struct ownusage *own)
{
	mtx_enter(&parent->ps_mtx);
	parent->ps_cuticks += own->uticks + pr->ps_cuticks;
	parent->ps_csticks += own->sticks + pr->ps_csticks;
	parent->ps_cru.nvcsw += own->ru.nvcsw + pr->ps_cru.nvcsw;
	parent->ps_cru.nivcsw += own->ru.nivcsw + pr->ps_cru.nivcsw;
	parent->ps_cru.nflt += own->ru.nflt + pr->ps_cru.nflt;
	mtx_leave(&parent->ps_mtx);
}

int
sys_getrusage(SYSARGS)
{
	struct rusage ru;
	struct rucnt *cnt;
	uint64_t u, s;

	memset(&ru, 0, sizeof(ru));
	switch ((int)args[0]) {
	case RUSAGE_SELF:
		cnt = &p->p_p->ps_ru;
		u = p->p_p->ps_uticks;
		s = p->p_p->ps_sticks;
		break;
	case RUSAGE_THREAD:
		cnt = &p->p_ru;
		u = p->p_uticks;
		s = p->p_sticks;
		break;
	case RUSAGE_CHILDREN:
		cnt = &p->p_p->ps_cru;
		u = p->p_p->ps_cuticks;
		s = p->p_p->ps_csticks;
		break;
	default:
		return EINVAL;
	}
	ru.ru_utime.tv_sec = u / hz;
	ru.ru_utime.tv_usec = (u % hz) * (1000000 / hz);
	ru.ru_stime.tv_sec = s / hz;
	ru.ru_stime.tv_usec = (s % hz) * (1000000 / hz);
	rucnt_fill(cnt, &ru);
	if (p->p_vmspace)
		ru.ru_maxrss = p->p_vmspace->vm_pmap->pm_resident * 4;
	return copyout(&ru, (void *)args[1], sizeof(ru));
}

/*
 * The processes getpriority/setpriority(which, who) mean: PRIO_PROCESS
 * pid (0 = self), PRIO_PGRP pgid (0 = own group), PRIO_USER uid (0 =
 * own).  Calls fn on each; returns ESRCH if there is none.
 */
static int
prio_each(struct proc *p, int which, id_t who,
    int (*fn)(struct proc *, struct process *, void *), void *arg)
{
	struct process *pr;
	int found = 0, err = 0, e;

	/* fn runs under proctree_mtx and the target's ps_mtx */
	if (which == PRIO_USER && who == 0)
		who = p->p_ucred->cr_uid;
	PROCTREE_LOCK();
	switch (which) {
	case PRIO_PROCESS:
		pr = who == 0 ? p->p_p : prfind((pid_t)who);
		if (pr == NULL || (pr->ps_flags & PS_ZOMBIE))
			break;
		found = 1;
		mtx_enter(&pr->ps_mtx);
		err = fn(p, pr, arg);
		mtx_leave(&pr->ps_mtx);
		break;
	case PRIO_PGRP: {
		struct pgrp *pg = who == 0 ? p->p_p->ps_pgrp :
		    pgfind((pid_t)who);
		if (pg == NULL)
			break;
		LIST_FOREACH(pr, &pg->pg_members, ps_pglist)
			if (!(pr->ps_flags & PS_ZOMBIE)) {
				found = 1;
				mtx_enter(&pr->ps_mtx);
				if ((e = fn(p, pr, arg)) != 0)
					err = e;
				mtx_leave(&pr->ps_mtx);
			}
		break;
	}
	case PRIO_USER:
		LIST_FOREACH(pr, &allprocess, ps_list) {
			if (pr->ps_flags & (PS_ZOMBIE | PS_SYSTEM))
				continue;
			mtx_enter(&pr->ps_mtx);
			if (pr->ps_ucred->cr_uid == (uid_t)who) {
				found = 1;
				if ((e = fn(p, pr, arg)) != 0)
					err = e;
			}
			mtx_leave(&pr->ps_mtx);
		}
		break;
	default:
		err = EINVAL;
		found = 1;
	}
	PROCTREE_UNLOCK();
	return found ? err : ESRCH;
}

static int
prio_get(struct proc *p, struct process *pr, void *arg)
{
	int *low = arg;

	if (pr->ps_nice < *low)
		*low = pr->ps_nice;
	return 0;
}

static int
prio_set(struct proc *p, struct process *pr, void *arg)
{
	int n = *(int *)arg;
	struct ucred *cr = p->p_ucred, *tc = pr->ps_ucred;

	if (suser(p) != 0) {
		/* others' processes: never; own: only nicer */
		if (cr->cr_uid != tc->cr_uid && cr->cr_ruid != tc->cr_uid)
			return EPERM;
		if (n < pr->ps_nice)
			return EACCES;
	}
	sched_setnice(pr, n);
	return 0;
}

int
sys_getpriority(SYSARGS)
{
	int low = PRIO_MAX + 1, err;

	if ((err = prio_each(p, (int)args[0], (id_t)args[1], prio_get,
	    &low)) != 0)
		return err;
	retval[0] = low;
	return 0;
}

int
sys_setpriority(SYSARGS)
{
	int n = (int)args[2];

	if (n < PRIO_MIN)
		n = PRIO_MIN;
	if (n > PRIO_MAX)
		n = PRIO_MAX;
	return prio_each(p, (int)args[0], (id_t)args[1], prio_set, &n);
}

/* An RTC driver tells us the wall-clock time at boot. */
void
clock_set_boottime(time_t now)
{
	struct timespec up;

	kt_nanouptime(&up);
	boottime_set((now - up.tv_sec) * 1000000000LL);
}
