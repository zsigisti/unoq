/*
 * Scheduler, sleep and wakeup.
 *
 * EEVDF (Earliest Eligible Virtual Deadline First; Stoica and
 * Abdel-Wahab, 1995), written from the paper and Linux's description of
 * it, with BORE's burst penalty on top.
 *
 * One run queue for all CPUs, under sched_lock: every thread gets its share
 * of the whole machine without anybody moving threads around.  The price is
 * that lock, so nothing is done under it that can be done elsewhere.
 *
 *  - Each runnable thread has a weight (from its nice, 1.25x per step,
 *    1024 at nice 0) and a virtual runtime: real CPU time scaled by
 *    1024/weight.  V, the weighted average virtual runtime of every
 *    runnable thread (running ones included), is where a thread that got
 *    exactly its share would be.
 *  - A thread is eligible when its virtual runtime is not ahead of V (its
 *    lag, V - v, is >= 0: it is owed CPU).  Each thread asks for a slice
 *    of SCHED_SLICE_NS at a time; its virtual deadline is v + slice *
 *    1024/weight.  The next thread to run is the eligible one with the
 *    earliest deadline.
 *  - A thread that sleeps keeps its lag (clamped) and comes back at V -
 *    lag, so sleeping neither banks unlimited credit nor loses its place.
 *    A woken thread that is eligible with an earlier deadline than what
 *    some CPU runs preempts it.
 *  - BORE (Burst-Oriented Response Enhancer, Masahito Suzuki's idea):
 *    "burst" is the CPU time a thread used since it last slept.  The
 *    longer the bursts, the more nice levels are added to its weight
 *    (log2 of the burst past ~4 ms, 1.25 levels per doubling), so CPU
 *    hogs give way to threads that run briefly and sleep (a shell, an
 *    editor, a compositor) without anyone setting nice.  Bursts are
 *    smoothed over sleeps and inherited by children.  Boot option
 *    `nobore` turns it off (plain EEVDF); so does sysctl kern.1002=0
 *    (KERN_SCHED_BORE; `schedtest -B 0`).  Scores change at the next
 *    tick or wakeup.
 *
 * A running thread gives up the CPU by sleeping, or when a better thread
 * is waiting (its request ran out at a clock tick, or a wakeup preempted
 * it): at userret(), and with kernel preemption on also inside the kernel,
 * on the way out of any interrupt (kpreempt).  Spin locks and mutexes keep
 * interrupts off, so nobody who holds one is stopped; other code that uses
 * its CPU's data says so with crit_enter().  A CPU is asked to reschedule
 * by an IPI.  The clock ticks at 1000 Hz (1 ms), so a 3 ms slice is
 * enforced to within a tick.
 * sched_lock is held across cpu_switchto() and released by whichever
 * thread runs next (see sched_trampoline_unlock for new threads).
 */
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/waitstat.h>
#include <sys/witness.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <machine/cpu.h>
#include <machine/cpufunc.h>
#include <machine/intr.h>

#define SCHED_SLICE_NS	3000000ULL	/* request size: 3 ms */
#define NICE0_LOAD	1024
#define SCHED_PUSER	50		/* ps priority at nice 0 */
#define BORE_OFFSET	22		/* no penalty for bursts < 2^22 ns */
#define BORE_SCALE	1280		/* nice levels per doubling, /1024 */
#define BORE_MAXSCORE	39
#define FSHIFT		11
#define FSCALE		(1 << FSHIFT)

int	agtimer_poll(void);
void	led_rgb(int, int, int);
extern const char *panicstr;

TAILQ_HEAD(prochead, proc);

/*
 * On cache lines of its own: with all CPUs switching it is the busiest place
 * in the kernel, and those who wait for the lock keep reading its line.
 */
struct spinlock		sched_lock __aligned(64);

/*
 * What every wakeup and every switch look at, together under sched_lock.
 *
 * V = vbase + vsum / vload over every runnable thread (p_onrq: queued or
 * running).  Keys are kept relative to vbase, which the clock moves to V, so
 * the weighted sum stays small.
 */
static struct {
	uint64_t	vbase;
	int64_t		vsum;		/* sum of weight * (v - vbase) */
	int64_t		vload;		/* sum of weights */
	struct prochead	runq;
	volatile int	nrunq;		/* threads on runq (not running) */
	uint32_t	idle;		/* CPUs (bits) with nothing to run */
	uint32_t	kicked;		/* CPUs on their way to mi_switch */
	uint64_t	deadline[MAXCPUS]; /* of the thread each CPU runs */
} sq __aligned(64) = { .runq = TAILQ_HEAD_INITIALIZER(sq.runq) };
#define vbase	sq.vbase
#define vsum	sq.vsum
#define vload	sq.vload
#define runq	sq.runq
#define nrunq	sq.nrunq

int			nowake;		/* tsleep ident nobody wakes: a pure sleep */
/*
 * Sleepers by channel, and apart from that the ones with a timeout, which
 * the clock looks through every tick.  Both under sched_lock.
 */
#define SLPQ_N		128		/* a power of 2 */
static struct prochead	sleepqs[SLPQ_N];
static struct prochead	tmoq = TAILQ_HEAD_INITIALIZER(tmoq);
static uint32_t		sched_cpus;	/* CPUs (bits) that have got here */

static inline struct prochead *
slpq(const volatile void *chan)
{
	uintptr_t c = (uintptr_t)chan;

	return &sleepqs[((c >> 3) ^ (c >> 10) ^ (c >> 17)) & (SLPQ_N - 1)];
}
int			kpreempt_mode;	/* KPREEMPT_*, boot option `preempt' */
int			sched_bore = 1;	/* kern.1002 (KERN_SCHED_BORE) */

/* ---- stall watchdog ---- */

/*
 * Hang report.  Without kernel preemption, or with nobody waiting, a CPU that
 * stays in kernel mode (not idle, not in user mode) for 5 s without
 * passing through mi_switch() is spinning; one whose clock stopped
 * ticking spins with interrupts off.  Every CPU counts its own stall in
 * its tick; CPU 0 checks them all and reports once per stretch, and
 * with panic=reboot resets the board after 15 s.
 */
void
stall_tick(int user)
{
	struct cpu_info *ci = curcpu();

	if (user || ci->ci_curproc == NULL ||
	    ci->ci_curproc == ci->ci_idleproc ||
	    ci->ci_nswitch != ci->ci_stall_seen) {
		ci->ci_stall_seen = ci->ci_nswitch;
		ci->ci_stall_ticks = 0;
	} else
		ci->ci_stall_ticks++;
}

static void
stall_report(int cpu, const char *why)
{
	printf("\nhang: cpu%d %s for 5 s\n", cpu, why);
	for (int i = 0; i < MAXCPUS; i++) {
		struct proc *p = cpu_info[i].ci_curproc;

		if (!(cpu_info[i].ci_flags & CPUF_PRESENT))
			continue;
		printf("hang: cpu%d: %s tid %d stat %d wmesg %s\n", i,
		    p && p->p_p ? p->p_p->ps_comm : "-", p ? p->p_tid : -1,
		    p ? (int)p->p_stat : -1,
		    p && p->p_wmesg ? p->p_wmesg : "-");
	}
	{
		void *timeout_running_fn(void), taskq_report(void);
		printf("hang: softclock runs %p\n", timeout_running_fn());
		taskq_report();
	}
}

/* hardclock, CPU 0 */
void
stall_watch(void)
{
	static uint64_t last_ticks[MAXCPUS], frozen_since[MAXCPUS];
	static int reported[MAXCPUS];
	uint64_t five = 5 * (uint64_t)hz;

	for (int i = 0; i < MAXCPUS; i++) {
		struct cpu_info *ci = &cpu_info[i];
		uint64_t t = __atomic_load_n(&ci->ci_ticks, __ATOMIC_RELAXED);
		uint64_t stalled;
		const char *why = "in the kernel without switching";

		if (!(ci->ci_flags & CPUF_RUNNING))
			continue;
		/* its clock stopped: count from our ticks instead (an idle
		 * CPU may legitimately stop its timer) */
		if (t != last_ticks[i] || ci->ci_curproc == NULL ||
		    ci->ci_curproc == ci->ci_idleproc) {
			last_ticks[i] = t;
			frozen_since[i] = ticks;
		}
		stalled = __atomic_load_n(&ci->ci_stall_ticks,
		    __ATOMIC_RELAXED);
		if (ticks - frozen_since[i] >= five) {
			stalled = ticks - frozen_since[i];
			why = "without clock ticks (interrupts off)";
		}
		if (stalled < five) {
			reported[i] = 0;
			continue;
		}
		if (reported[i] == 0) {
			reported[i] = 1;
			stall_report(i, why);
		}
		if (reported[i] == 1 && stalled >= 3 * five &&
		    cmdline_get("panic") &&
		    strcmp(cmdline_get("panic"), "reboot") == 0) {
			reported[i] = 2;
			printf("hang: cpu%d still stuck after 15 s, resetting "
			    "(panic=reboot)\n", i);
			cpu_reset();
		}
	}
}

/* ---- run queue (EEVDF + BORE) ---- */

uint32_t sched_loadavg[3];		/* load average, FSCALE fixed point */

/* weight per nice -20..19: 1024 at 0, x1.25 per step (as Linux's table) */
static const uint32_t nice_weight[40] = {
	88761, 71755, 56483, 46273, 36291, 29154, 23254, 18705, 14949, 11916,
	9548, 7620, 6100, 4904, 3906, 3121, 2501, 1991, 1586, 1277,
	1024, 820, 655, 526, 423, 335, 272, 215, 172, 137,
	110, 87, 70, 56, 45, 36, 29, 23, 18, 15,
};

void
sched_init(void)
{
	for (int i = 0; i < SLPQ_N; i++)
		TAILQ_INIT(&sleepqs[i]);
}

static inline int64_t
vkey(struct proc *p)
{
	return (int64_t)(p->p_vruntime - vbase);
}

static uint64_t
avg_vruntime(void)
{
	return vload ? vbase + vsum / vload : vbase;
}

/* v <= V, without the division */
static inline int
eligible(struct proc *p)
{
	return vkey(p) * vload <= vsum;
}

/* ns of real time as virtual time for p */
static inline uint64_t
vtime(struct proc *p, uint64_t ns)
{
	return ns * NICE0_LOAD / p->p_weight;
}

static inline int
before(uint64_t a, uint64_t b)
{
	return (int64_t)(a - b) < 0;
}

static void
avg_add(struct proc *p)
{
	vsum += (int64_t)p->p_weight * vkey(p);
	vload += p->p_weight;
}

static void
avg_sub(struct proc *p)
{
	vsum -= (int64_t)p->p_weight * vkey(p);
	vload -= p->p_weight;
}

/* log2(x) in 1/256 steps, x > 0 */
static uint32_t
log2_q8(uint64_t x)
{
	int msb = 63 - __builtin_clzll(x);
	uint32_t frac = msb >= 8 ? (uint32_t)(x >> (msb - 8)) :
	    (uint32_t)(x << (8 - msb));

	return (uint32_t)msb << 8 | (frac & 0xff);
}

/* BORE: nice levels added for the thread's burst (now or smoothed) */
static int
bore_score(struct proc *p)
{
	uint64_t b = p->p_burst > p->p_prevburst ? p->p_burst :
	    p->p_prevburst;
	int64_t l;
	int sc;

	if (!sched_bore || b == 0)
		return 0;
	l = (int64_t)log2_q8(b) - (BORE_OFFSET << 8);
	if (l <= 0)
		return 0;
	sc = (int)((l * BORE_SCALE) >> 18);	/* /256 (q8), /1024 (scale) */
	return sc > BORE_MAXSCORE ? BORE_MAXSCORE : sc;
}

/* A sleep ends a burst: rise halfway towards it, forget a quarter. */
static void
bore_burst_end(struct proc *p)
{
	if (p->p_burst > p->p_prevburst)
		p->p_prevburst += (p->p_burst - p->p_prevburst) >> 1;
	else
		p->p_prevburst -= (p->p_prevburst - p->p_burst) >> 2;
	p->p_burst = 0;
}

/* Weight from nice + burst score; also what ps shows (priority, estcpu). */
static uint32_t
calc_weight(struct proc *p)
{
	int n;

	p->p_bscore = bore_score(p);
	n = p->p_p->ps_nice + p->p_bscore;
	if (n < -20)
		n = -20;
	if (n > 19)
		n = 19;
	p->p_usrpri = p->p_priority = (u_char)(SCHED_PUSER + 2 * n);
	p->p_estcpu = p->p_bscore;
	return nice_weight[n + 20];
}

/* sorted by deadline; sched_lock held */
static void
runq_insert(struct proc *p)
{
	struct proc *q;

	p->p_queued = 1;
	nrunq++;
	TAILQ_FOREACH(q, &runq, p_runq)
		if (before(p->p_deadline, q->p_deadline)) {
			TAILQ_INSERT_BEFORE(q, p, p_runq);
			return;
		}
	TAILQ_INSERT_TAIL(&runq, p, p_runq);
}

static void
runq_remove(struct proc *p)
{
	TAILQ_REMOVE(&runq, p, p_runq);
	p->p_queued = 0;
	nrunq--;
}

/*
 * The eligible queued thread with the earliest deadline.  When no queued
 * one is eligible (those owed CPU are running on other CPUs), the one
 * furthest behind.  O(n) in the worst case: fine for the dozens of
 * runnable threads this machine has.
 */
static struct proc *
runq_pick(void)
{
	struct proc *p, *behind = NULL;

	TAILQ_FOREACH(p, &runq, p_runq) {
		if (eligible(p))
			return p;
		if (behind == NULL || before(p->p_vruntime, behind->p_vruntime))
			behind = p;
	}
	return behind;
}

/*
 * Charge the running thread p for the CPU time since p_exec_start.
 * Returns 1 when its request ran out and it got a new deadline.
 */
static int
update_curr(struct proc *p, uint64_t now)
{
	uint64_t delta = now - p->p_exec_start, dv;

	if ((int64_t)delta <= 0)
		return 0;
	p->p_exec_start = now;
	p->p_burst += delta;
	if (!p->p_onrq)
		return 0;
	dv = vtime(p, delta);
	p->p_vruntime += dv;
	vsum += (int64_t)p->p_weight * (int64_t)dv;
	if (before(p->p_vruntime, p->p_deadline))
		return 0;
	p->p_deadline = p->p_vruntime + vtime(p, SCHED_SLICE_NS);
	sq.deadline[cpu_number()] = p->p_deadline;
	return 1;
}

/*
 * New weight for a runnable thread.  Its lag and the time left to its
 * deadline scale by old/new weight, which leaves V where it was.
 */
static void
reweight(struct proc *p, uint32_t w)
{
	uint64_t V;
	int64_t lag, rdl;
	int queued = p->p_queued;

	if (w == p->p_weight)
		return;
	if (!p->p_onrq) {
		p->p_weight = w;
		return;
	}
	if (queued)
		runq_remove(p);
	V = avg_vruntime();
	lag = (int64_t)(V - p->p_vruntime);
	rdl = (int64_t)(p->p_deadline - p->p_vruntime);
	avg_sub(p);
	lag = lag * (int64_t)p->p_weight / (int64_t)w;
	rdl = rdl * (int64_t)p->p_weight / (int64_t)w;
	p->p_weight = w;
	p->p_vruntime = V - lag;
	p->p_deadline = p->p_vruntime + rdl;
	avg_add(p);
	if (queued)
		runq_insert(p);
	else
		sq.deadline[p->p_cpu] = p->p_deadline;
}

/* p stops being runnable: remember its lag, clamped to about 2 slices */
static void
dequeue_entity(struct proc *p)
{
	int64_t lag = (int64_t)(avg_vruntime() - p->p_vruntime);
	uint64_t tick = 1000000000ULL / hz;
	int64_t lim = (int64_t)vtime(p, 2 * SCHED_SLICE_NS > tick ?
	    2 * SCHED_SLICE_NS : tick);

	if (lag > lim)
		lag = lim;
	if (lag < -lim)
		lag = -lim;
	p->p_vlag = lag;
	p->p_vowed = avg_vruntime() - (uint64_t)lag;
	p->p_lagweight = p->p_weight;
	avg_sub(p);
	p->p_onrq = 0;
}

/*
 * p becomes runnable: placed at V - lag.  Adding p moves V towards p, so
 * the lag is scaled by (W + w)/W first, which leaves p with the lag it
 * had once it is in (Linux does the same).
 *
 * A debt (lag < 0) is paid off while p sleeps, as V moves on to where p
 * was; Linux gets there by leaving p in the average until then.  Kept and
 * scaled up at every wakeup it would only grow, and a thread that runs
 * for 50 us at a time would wait for a clock tick again and again.
 */
static void
enqueue_entity(struct proc *p)
{
	uint64_t V = avg_vruntime();
	int64_t lag = p->p_vlag;

	p->p_weight = calc_weight(p);
	if (lag < 0) {
		p->p_vruntime = before(V, p->p_vowed) ? p->p_vowed : V;
		goto placed;
	}
	if (p->p_lagweight && p->p_lagweight != p->p_weight)
		lag = lag * (int64_t)p->p_lagweight / (int64_t)p->p_weight;
	if (vload)
		lag = lag * (vload + p->p_weight) / vload;
	p->p_vruntime = V - lag;
placed:
	p->p_deadline = p->p_vruntime + vtime(p, SCHED_SLICE_NS);
	avg_add(p);
	p->p_onrq = 1;
}

/* nice(1)/renice(8): new nice for every thread of pr (ps_mtx held) */
void
sched_setnice(struct process *pr, int n)
{
	struct proc *p;

	spin_lock(&sched_lock);
	pr->ps_nice = n;
	TAILQ_FOREACH(p, &pr->ps_threads, p_thr_link)
		reweight(p, calc_weight(p));
	spin_unlock(&sched_lock);
}

/*
 * Make p runnable.  An idle CPU gets an IPI; otherwise, if p is eligible
 * and its deadline is earlier than that of some CPU's thread, the CPU
 * whose thread has the latest deadline is asked to reschedule.  One that
 * was asked and has not switched yet (sq.kicked) is taken: two threads
 * woken together go to two CPUs.  sched_lock held.
 */
void
sched_add(struct proc *p)
{
	uint32_t others;
	int cpu, self = cpu_number();

	if (!p->p_onrq)
		enqueue_entity(p);
	p->p_stat = SRUN;
	p->p_woken = READ_SPECIALREG(cntvct_el0);
	runq_insert(p);
	if ((others = sq.idle & ~sq.kicked) != 0)
		cpu = __builtin_ctz(others);
	else {
		if (!eligible(p))
			return;
		cpu = -1;
		others = sched_cpus & ~sq.kicked;
		for (; others != 0; others &= others - 1) {
			int i = __builtin_ctz(others);

			if (before(p->p_deadline, sq.deadline[i]) &&
			    (cpu < 0 ||
			    before(sq.deadline[cpu], sq.deadline[i])))
				cpu = i;
		}
		if (cpu < 0)
			return;
	}
	sq.kicked |= 1U << cpu;
	if (cpu == self)
		curcpu()->ci_want_resched = 1;
	else
		intr_send_ipi(cpu, IPI_RESCHED);
}

/*
 * New thread, not yet runnable: no lag, and the creator's burst history
 * (BORE), so a CPU hog's children start out as what they likely are.
 */
void
sched_fork(struct proc *parent, struct proc *p)
{
	p->p_onrq = p->p_queued = 0;
	p->p_vlag = 0;
	p->p_lagweight = 0;
	p->p_burst = 0;
	p->p_prevburst = 0;
	if (parent && parent != curcpu()->ci_idleproc)
		p->p_prevburst = parent->p_burst > parent->p_prevburst ?
		    parent->p_burst : parent->p_prevburst;
	p->p_weight = calc_weight(p);
}

static void preempt(void);

/* On the way back to user mode somebody else wants the CPU (userret). */
void
sched_userret(void)
{
	preempt();
}

/*
 * The load is sampled on every tick, by CPU 0, before the tick wakes
 * anybody.  Looking once a second from schedcpu's own thread counted all
 * the threads that a timeout had woken in the same tick for a few
 * microseconds: a poll() per idle daemon, a load of 8 on an idle board.
 */
static volatile uint32_t load_sum, load_ticks;

/* Ticks that CPU 0 skipped: every CPU was idle, so they count as no load. */
void
sched_loadskip(uint64_t n)
{
	__atomic_fetch_add(&load_ticks, (uint32_t)n, __ATOMIC_RELAXED);
}

void
sched_loadtick(void)
{
	uint32_t n = nrunq;

	for (int i = 0; i < ncpus; i++)
		if ((cpu_info[i].ci_flags & CPUF_RUNNING) &&
		    cpu_info[i].ci_curproc != cpu_info[i].ci_idleproc)
			n++;
	__atomic_fetch_add(&load_sum, n, __ATOMIC_RELAXED);
	__atomic_fetch_add(&load_ticks, 1, __ATOMIC_RELAXED);
}

/*
 * Once a second: the load average and every thread's %cpu.  A thread so
 * it can sleep between passes.
 */
static const uint32_t cexp[3] = {	/* exp(-1/60), exp(-1/300), exp(-1/900) */
	2014, 2041, 2046
};
#define CCPU	1948			/* exp(-1/20): %cpu half-life ~14 s */

void
schedcpu_once(void)
{
	extern struct proclist allthreads;
	struct proc *p;
	uint32_t sum = __atomic_exchange_n(&load_sum, 0, __ATOMIC_RELAXED);
	uint32_t n = __atomic_exchange_n(&load_ticks, 0, __ATOMIC_RELAXED);
	uint64_t load = n ? (uint64_t)sum * FSCALE / n : 0;

	for (int i = 0; i < 3; i++)
		sched_loadavg[i] = (cexp[i] * (uint64_t)sched_loadavg[i] +
		    load * (FSCALE - cexp[i])) >> FSHIFT;

	PROCTREE_LOCK();	/* allthreads */
	LIST_FOREACH(p, &allthreads, p_list) {
		if (p->p_stat == SIDL || p->p_stat == SZOMB ||
		    p == cpu_info[p->p_cpu].ci_idleproc)
			continue;
		uint32_t ticks1 = (uint32_t)p->p_cpticks;
		p->p_cpticks = 0;
		p->p_pctcpu = (uint32_t)(((uint64_t)p->p_pctcpu * CCPU +
		    (uint64_t)(FSCALE - CCPU) * (ticks1 * FSCALE / hz))
		    >> FSHIFT);
	}
	PROCTREE_UNLOCK();
}

static void
schedcpu(void *arg)
{
	/* sched_lock, PROCTREE_LOCK; only this thread writes the averages */
	for (;;) {
		tsleep(&nowake, 0, "schedcpu", hz);
		schedcpu_once();
	}
}

void
sched_start(void)
{
	if (cmdline_get("nobore") != NULL) {
		sched_bore = 0;
		printf("sched: EEVDF without BORE\n");
	}
	kthread_create(schedcpu, NULL, "schedcpu");
	const char *how = cmdline_get("preempt");
	if (how != NULL) {
		kpreempt_mode = strncmp(how, "stress", 6) == 0 ?
		    KPREEMPT_STRESS : KPREEMPT_ON;
		printf("sched: the kernel is preemptible%s\n",
		    kpreempt_mode == KPREEMPT_STRESS ? ", all the time" : "");
	}
}

/* A new thread starts, with interrupts on. */
void
sched_trampoline_unlock(void)
{
	sched_lock.saved_daif = 0;
	spin_unlock(&sched_lock);
}

/*
 * Give up the CPU.  Caller holds sched_lock and has set curproc's state:
 * SRUN and queued (preempt, yield), or SSLEEP, SSTOP, SDEAD..., which
 * take it out of the runnable set.
 */
void
mi_switch(void)
{
	struct cpu_info *ci = curcpu();
	struct proc *old = ci->ci_curproc, *new;
	uint64_t now = nsecuptime(), daif;
	uint32_t me = 1U << ci->ci_cpuid;

	KASSERT(spin_held_here(&sched_lock));
	KASSERT(old->p_crit == 0);
	ci->ci_nswitch++;		/* progress, for the stall watchdog */
	if (old != ci->ci_idleproc && old->p_stat != SRUN) {
		update_curr(old, now);
		if (old->p_stat == SSLEEP || old->p_stat == SSTOP)
			bore_burst_end(old);
		if (old->p_onrq)
			dequeue_entity(old);
	}
	new = runq_pick();
	if (ci->ci_giveup) {
		if (new == old)
			new = NULL;		/* another CPU shall take it */
		else
			ci->ci_giveup = 0;
	}
	if (new != NULL)
		runq_remove(new);
	else
		new = ci->ci_idleproc;
	ci->ci_want_resched = 0;
	sq.kicked &= ~me;
	if (new == ci->ci_idleproc)
		sq.idle |= me;
	else {
		sq.idle &= ~me;
		sq.deadline[ci->ci_cpuid] = new->p_deadline;
	}
	new->p_exec_start = now;
	if (new->p_woken != 0) {
		waitstat_woken(new->p_woken, READ_SPECIALREG(cntvct_el0));
		new->p_woken = 0;
	}
	if (new == old) {
		old->p_stat = SONPROC;
		return;
	}
	ci->ci_nswtch++;
	/* its process is there even if it is dead: the reaper lets go of it */
	if (old == ci->ci_idleproc)
		;
	else if (old->p_stat == SRUN) {
		old->p_ru.nivcsw++;
		old->p_p->ps_ru.nivcsw++;
	} else {
		old->p_ru.nvcsw++;
		old->p_p->ps_ru.nvcsw++;
	}
	/*
	 * Whoever switches back to old has taken sched_lock again, and what
	 * the lock keeps is its interrupt mask, not old's.
	 */
	daif = sched_lock.saved_daif;
	cpu_switchto(old, new);
	sched_lock.saved_daif = daif;
}

/* Put curproc back on the run queue and switch; skip: as sched_yield(2) */
static void
requeue_switch(int skip)
{
	struct proc *p = curproc;

	cpu_regs_save();
	spin_lock(&sched_lock);
	if (p != curcpu()->ci_idleproc) {
		update_curr(p, nsecuptime());
		if (!p->p_onrq)
			enqueue_entity(p);
		else if (skip && nrunq > 0) {
			/* give up the rest of this request (Linux does too) */
			uint64_t dv = p->p_deadline - p->p_vruntime;
			p->p_vruntime = p->p_deadline;
			vsum += (int64_t)p->p_weight * (int64_t)dv;
			p->p_deadline += vtime(p, SCHED_SLICE_NS);
		}
		p->p_stat = SRUN;
		runq_insert(p);			/* no IPIs: we pick next */
	}
	mi_switch();
	spin_unlock(&sched_lock);
}

static void
preempt(void)
{
	requeue_switch(0);
}

void
yield(void)
{
	requeue_switch(1);
}


/*
 * The way out of an interrupt that came while in the kernel, interrupts
 * still off: let a better thread have the CPU now.  The thread that was
 * interrupted goes on from here later, maybe on another CPU.
 *
 * KPREEMPT_STRESS is for finding code that can't stand that: the thread is
 * stopped at every interrupt, better one or not, and handed to another CPU,
 * and the next interrupt follows soon, at a time nobody can guess.  In QEMU
 * interrupts only come between translated blocks; one instruction per block
 * (-accel tcg,one-insn-per-tb=on) lets them in everywhere.
 */
void
kpreempt(void)
{
	struct cpu_info *ci = curcpu();
	struct proc *p = curproc;

	if (kpreempt_mode == KPREEMPT_OFF || ci->ci_idepth != 0 || p == NULL ||
	    p == ci->ci_idleproc || p->p_crit != 0 || panicstr != NULL)
		return;
	if (kpreempt_mode == KPREEMPT_STRESS) {
		uint32_t r = (uint32_t)READ_SPECIALREG(cntvct_el0) *
		    2654435761U >> 8;

		agtimer_hr_arm(nsecuptime() + 5000 + r % 100000);
		if (ncpus > 1) {
			ci->ci_giveup = 1;
			intr_send_ipi((ci->ci_cpuid + 1 + r % (ncpus - 1)) %
			    ncpus, IPI_RESCHED);
		}
	} else if (!ci->ci_want_resched)
		return;
	ci->ci_nkpreempt++;
	requeue_switch(kpreempt_mode == KPREEMPT_STRESS);
	if (curcpu() != ci)
		curcpu()->ci_nkmoved++;
}

/* The end of a critical section during which somebody asked for the CPU. */
void
crit_resched(void)
{
	uint64_t s = intr_disable();

	if (!(s & PSR_I))	/* else it's inside a spin lock */
		kpreempt();
	intr_restore(s);
}

/*
 * For long loops in the kernel, where they hold no spin lock: let whoever
 * should run now have the CPU.  After 10 ms go through the scheduler in any
 * case, so that the watchdog sees a loop that gets on with its work.
 */
void
sched_pause(void)
{
	struct cpu_info *ci = curcpu();

	if (ci->ci_want_resched || ci->ci_stall_ticks > (uint64_t)hz / 100)
		preempt();
}

void
need_resched(void)
{
	curcpu()->ci_want_resched = 1;
}

static void wake(struct proc *);

/* Clock interrupt, every CPU. */
void
sched_tick(void)
{
	struct cpu_info *ci = curcpu();
	struct proc *p = ci->ci_curproc, *q, *nq;

	ci->ci_ticks++;
	spin_lock(&sched_lock);
	if (p && p != ci->ci_idleproc) {
		int done;

		p->p_cpticks++;
		done = update_curr(p, nsecuptime());
		if (p->p_onrq && bore_score(p) != p->p_bscore)
			reweight(p, calc_weight(p));
		/*
		 * Run to parity: the thread keeps the CPU until its request
		 * is done, then the earliest eligible deadline wins.
		 */
		if (done && nrunq && (q = runq_pick()) != NULL &&
		    eligible(q) && (!eligible(p) ||
		    before(q->p_deadline, p->p_deadline)))
			ci->ci_want_resched = 1;
	} else if (p == ci->ci_idleproc)
		ci->ci_idle_ticks++;

	if (ci->ci_cpuid == 0) {
		/* sleep timeouts */
		for (q = TAILQ_FIRST(&tmoq); q; q = nq) {
			nq = TAILQ_NEXT(q, p_tmoq);
			if (q->p_sleepend && q->p_sleepend <= ticks) {
				q->p_slptimeo = 1;
				wake(q);	/* a stopped sleeper stays stopped */
			}
		}
		/* move vbase to V: keys stay small */
		uint64_t V = avg_vruntime();
		vsum -= (int64_t)(V - vbase) * vload;
		vbase = V;
		if (nrunq && ci->ci_curproc == ci->ci_idleproc)
			ci->ci_want_resched = 1;
	}
	spin_unlock(&sched_lock);
}

/* ---- sleep / wakeup ---- */

extern int selchan;
extern volatile u_int selgen;

static int sleep_common(const volatile void *, int, const char *, int,
    uint64_t (*)(void *), void *, int (*)(const void *), const void *);

int
tsleep(const volatile void *chan, int pri, const char *wmesg, int timo)
{
	return sleep_interlocked(chan, pri, wmesg, timo, NULL, NULL);
}

/*
 * tsleep unless done(arg): the condition is checked again under
 * sched_lock, on the way to the sleep queue.  A waker that makes it true
 * before it calls wakeup() (which takes sched_lock) is therefore never
 * missed, without a lock of its own.  done() may not lock or sleep.
 * Returns 0 at once when it is already true.
 */
int
tsleep_unless(const volatile void *chan, int pri, const char *wmesg,
    int timo, int (*done)(const void *), const void *arg)
{
	return sleep_common(chan, pri, wmesg, timo, NULL, NULL, done, arg);
}

/*
 * tsleep with an interlock: unlock(arg) runs once we are on the sleep
 * queue (under sched_lock, interrupts off), so a wakeup issued by whoever
 * takes the interlock next can't be lost.  unlock() must not take
 * sched_lock or restore the interrupt mask; it returns the interrupt
 * state to restore after the sleep (msleep: the mask saved by
 * mtx_enter), or INTR_KEEP.
 */
int
sleep_interlocked(const volatile void *chan, int pri, const char *wmesg,
    int timo, uint64_t (*unlock)(void *), void *arg)
{
	return sleep_common(chan, pri, wmesg, timo, unlock, arg, NULL, NULL);
}

static int
sleep_common(const volatile void *chan, int pri, const char *wmesg,
    int timo, uint64_t (*unlock)(void *), void *arg,
    int (*done)(const void *), const void *darg)
{
	struct proc *p = curproc;
	int err = 0;
	uint64_t daif = INTR_KEEP;

	KASSERT(p != curcpu()->ci_idleproc);
	/*
	 * Check before sleeping so a pending signal is not lost.  Not with an
	 * interlock held: acting on a signal takes proctree_mtx and ps_mtx
	 * and may stop the thread; the check under sched_lock below catches
	 * it instead and lets go of the interlock first.
	 */
	if ((pri & PCATCH) && unlock == NULL) {
		if ((err = sleep_signal_check(p)) != 0)
			return err;
	}
	/*
	 * Get on the sleep queue before letting go of the interlock: the
	 * caller checked its condition under it, and a wakeup() from another
	 * CPU in between would otherwise find nobody to wake and be lost
	 * (sleeps without a timeout then hang for good).
	 */
	cpu_regs_save();
	spin_lock(&sched_lock);
	/*
	 * A signal, stop or single-threading posted since the check: the
	 * poster changed it before taking sched_lock, so it is visible here,
	 * and anything later finds us asleep and wakes us.  Look again after
	 * each check, until there is nothing: a SIGCONT can take back the
	 * stop we saw, and a SIGKILL come right after.
	 */
	while ((pri & PCATCH) && sleep_interrupted(p)) {
		spin_unlock(&sched_lock);
		if (unlock != NULL) {
			/* the interlock goes first; the caller rechecks */
			daif = unlock(arg);
			if (daif != INTR_KEEP)
				intr_restore(daif);
			return sleep_signal_check(p);
		}
		if ((err = sleep_signal_check(p)) != 0)
			return err;
		if ((p->p_siglist | p->p_p->ps_siglist) & p->p_sigdivert)
			return 0;	/* what sigwait waits for is here */
		spin_lock(&sched_lock);
	}
	if (done != NULL && done(darg)) {	/* never with an interlock */
		spin_unlock(&sched_lock);
		return 0;
	}
	if (chan == &selchan && p->p_selcheck) {
		p->p_selcheck = 0;
		if (p->p_selseen != selgen) {
			/* woken between the scan and here: scan again */
			spin_unlock(&sched_lock);
			if (unlock && (daif = unlock(arg)) != INTR_KEEP)
				intr_restore(daif);
			return 0;
		}
	}
	p->p_wchan = chan;
	p->p_wmesg = wmesg;
	p->p_slptimeo = 0;
	p->p_sleepend = timo ? ticks + timo : 0;
	if ((p->p_sleepns = p->p_sleepns_req) != 0) {
		p->p_sleepns_req = 0;
		p->p_hrcpu = cpu_number();
		agtimer_hr_arm(p->p_sleepns);
	}
	if (pri & PCATCH)
		PFLAG_SET(p, P_SINTR);
	else
		PFLAG_CLR(p, P_SINTR);
	p->p_stat = SSLEEP;
	TAILQ_INSERT_TAIL(slpq(chan), p, p_runq);
	if ((p->p_ontmoq = p->p_sleepend != 0 || p->p_sleepns != 0))
		TAILQ_INSERT_TAIL(&tmoq, p, p_tmoq);
	if (unlock)
		daif = unlock(arg);
	mi_switch();
	PFLAG_CLR(p, P_SINTR);
	p->p_wchan = NULL;
	p->p_sleepend = 0;
	p->p_sleepns = 0;
	if (p->p_slptimeo)
		err = EWOULDBLOCK;
	spin_unlock(&sched_lock);
	if (daif != INTR_KEEP)
		intr_restore(daif);
	if (err)
		return err;
	if ((pri & PCATCH) && (err = sleep_signal_check(p)) != 0)
		return err;
	return 0;
}

static void wake(struct proc *);

/*
 * Sleep until the absolute time deadline (nsecuptime) at the latest, with
 * the timer interrupt programmed for it rather than the next tick: a 2 ms
 * nanosleep woke ~1 ms late at hz 1000.  EWOULDBLOCK when it expired.
 */
int
tsleep_until(const volatile void *chan, int pri, const char *wmesg,
    uint64_t deadline)
{
	uint64_t now = nsecuptime();

	if (deadline <= now)
		return EWOULDBLOCK;
	curproc->p_sleepns_req = deadline;
	/* the tick timeout stays as a backstop, one tick past the deadline */
	int err = tsleep_nsec(chan, pri, wmesg, deadline - now + tick_nsec);
	curproc->p_sleepns_req = 0;
	return err;
}

/*
 * Timer interrupt on cpu: wake every sleeper whose exact deadline passed
 * and return the earliest deadline still armed on this CPU (0: none).
 */
uint64_t
sched_hrexpire(uint64_t now, int cpu)
{
	struct proc *q, *nq;
	uint64_t next = 0;
	int woke = 0;

	spin_lock(&sched_lock);
	for (q = TAILQ_FIRST(&tmoq); q; q = nq) {
		nq = TAILQ_NEXT(q, p_tmoq);
		if (q->p_sleepns == 0)
			continue;
		if (q->p_sleepns <= now) {
			q->p_sleepns = 0;
			q->p_slptimeo = 1;
			wake(q);
			woke = 1;
		} else if (q->p_hrcpu == cpu && (next == 0 || q->p_sleepns < next))
			next = q->p_sleepns;
	}
	if (woke)
		curcpu()->ci_want_resched = 1;
	spin_unlock(&sched_lock);
	return next;
}

int
tsleep_nsec(const volatile void *chan, int pri, const char *wmesg,
    uint64_t nsec)
{
	uint64_t t;

	if (nsec == 0)
		return tsleep(chan, pri, wmesg, 0);
	t = (nsec * hz + 999999999ULL) / 1000000000ULL;
	if (t == 0)
		t = 1;
	if (t > 0x7fffffff)
		t = 0;
	return tsleep(chan, pri, wmesg, (int)t);
}

/* sched_lock held */
static void
wake(struct proc *p)
{
	TAILQ_REMOVE(slpq(p->p_wchan), p, p_runq);
	if (p->p_ontmoq) {
		TAILQ_REMOVE(&tmoq, p, p_tmoq);
		p->p_ontmoq = 0;
	}
	p->p_wchan = NULL;
	if (p->p_stat == SSLEEP)
		sched_add(p);
}

/*
 * poll/select sleep on selchan.  A descriptor that is not ready remembers
 * who asked (selrecord), one thread or "several"; the event that makes it
 * ready wakes just those (selwakeup), and they scan again.  Record first,
 * then look at the state (or do both under the object's lock): then an
 * event in between is not lost.  The thread is only compared, never
 * followed, so a stale record costs a scan at worst.
 */
int selchan;
volatile u_int selgen;		/* bumped by every selwakeup (see selsnap) */
#define SEL_SEVERAL	((void *)-1)

void
selrecord(void **rec)
{
	void *old = __atomic_load_n(rec, __ATOMIC_RELAXED);

	if (old == curproc || old == SEL_SEVERAL)
		__atomic_thread_fence(__ATOMIC_SEQ_CST);
	else if (!__atomic_compare_exchange_n(rec, &old, old == NULL ?
	    (void *)curproc : SEL_SEVERAL, 0, __ATOMIC_SEQ_CST,
	    __ATOMIC_SEQ_CST))
		__atomic_store_n(rec, SEL_SEVERAL, __ATOMIC_SEQ_CST);
}

void
selwakeup(void **rec)
{
	struct proc *p, *np;
	void *who;

	__atomic_thread_fence(__ATOMIC_SEQ_CST);	/* the event, then this */
	if (__atomic_load_n(rec, __ATOMIC_RELAXED) == NULL ||
	    (who = __atomic_exchange_n(rec, NULL, __ATOMIC_ACQ_REL)) == NULL)
		return;
	spin_lock(&sched_lock);
	selgen++;
	for (p = TAILQ_FIRST(slpq(&selchan)); p; p = np) {
		np = TAILQ_NEXT(p, p_runq);
		if (p->p_wchan == &selchan && (who == SEL_SEVERAL || who == p))
			wake(p);
	}
	spin_unlock(&sched_lock);
}

/* wakeup() for callers already holding sched_lock (sleep interlocks) */
void
wakeup_locked(const volatile void *chan)
{
	struct proc *p, *np;

	for (p = TAILQ_FIRST(slpq(chan)); p; p = np) {
		np = TAILQ_NEXT(p, p_runq);
		if (p->p_wchan == chan)
			wake(p);
	}
}

int
sched_lock_held(void)
{
	return spin_held(&sched_lock);
}

void
wakeup(const volatile void *chan)
{
	spin_lock(&sched_lock);
	wakeup_locked(chan);
	spin_unlock(&sched_lock);
}

void
wakeup_one(const volatile void *chan)
{
	struct proc *p;

	spin_lock(&sched_lock);
	TAILQ_FOREACH(p, slpq(chan), p_runq)
		if (p->p_wchan == chan) {
			wake(p);
			break;
		}
	spin_unlock(&sched_lock);
}

/* Interrupt an interruptible sleep (signal delivery). sched_lock held. */
void
unsleep(struct proc *p)
{
	if (p->p_stat == SSLEEP && p->p_wchan)
		wake(p);
}

/* Make a stopped or sleeping thread runnable.  sched_lock held. */
void
setrunnable_locked(struct proc *p)
{
	switch (p->p_stat) {
	case SSLEEP:
		if (p->p_wchan)
			wake(p);
		break;
	case SSTOP:
		if (p->p_wchan) {
			/* stopped while asleep: back to sleep state */
			p->p_stat = SSLEEP;
		} else
			sched_add(p);
		break;
	default:
		break;
	}
}

void
setrunnable(struct proc *p)
{
	spin_lock(&sched_lock);
	setrunnable_locked(p);
	spin_unlock(&sched_lock);
}

/* Get a thread running on another CPU into the kernel.  sched_lock held. */
void
sched_kick(struct proc *p)
{
	if (p->p_stat == SONPROC && p->p_cpu != cpu_number())
		intr_send_ipi(p->p_cpu, IPI_RESCHED);
}

/*
 * The next tick that CPU 0 has to take, with every CPU idle: the earliest
 * sleep or timeout that ends then, or hardclock's own work.
 */
uint64_t
sched_next_tick(void)
{
	uint64_t hardclock_next(void), next = hardclock_next();
	struct proc *q;

	spin_lock(&sched_lock);
	TAILQ_FOREACH(q, &tmoq, p_tmoq)
		if (q->p_sleepend != 0 && q->p_sleepend < next)
			next = q->p_sleepend;
	if (nrunq)
		next = 0;
	spin_unlock(&sched_lock);
	return next;
}

/* CPU from can't keep its exact deadlines any longer: they are CPU to's. */
void
sched_hrmove(int from, int to)
{
	struct proc *q;

	spin_lock(&sched_lock);
	TAILQ_FOREACH(q, &tmoq, p_tmoq)
		if (q->p_sleepns != 0 && q->p_hrcpu == from)
			q->p_hrcpu = to;
	spin_unlock(&sched_lock);
}

void
sched_idle(void)
{
	struct cpu_info *ci = curcpu();
	uint32_t me = 1U << ci->ci_cpuid;

	for (;;) {
		intr_enable();
		if (ci->ci_giveup) {
			ci->ci_giveup = 0;
			delay(20);
		}
		spin_lock(&sched_lock);
		if (nrunq) {
			mi_switch();
			spin_unlock(&sched_lock);
			continue;
		}
		sq.kicked &= ~me;
		sq.idle |= me;
		sched_cpus |= me;
		spin_unlock(&sched_lock);
		if (ci->ci_cpuid == 0 && agtimer_poll()) {
			/* no timer interrupt: cannot sleep in wfi */
			static int shown;
			if (!shown) {
				shown = 1;
				led_rgb(1, 1, 0);	/* yellow */
			}
			ci->ci_want_resched = 0;
			continue;
		}
		/* masked, so that an IPI from now on ends the wfi */
		intr_disable();
		if (!ci->ci_want_resched) {
			if (agtimer_idle_enter())
				cpu_deep_idle();
			else
				wfi();
			agtimer_idle_exit();
		}
		ci->ci_want_resched = 0;
	}
}

size_t
sched_stat(char *buf, size_t len)
{
	size_t o = 0;
	for (int i = 0; i < ncpus && o < len; i++)
		o += snprintf(buf + o, len - o, "cpu%d %llu %llu\n", i,
		    cpu_info[i].ci_ticks, cpu_info[i].ci_idle_ticks);
	return o < len ? o : len;
}
