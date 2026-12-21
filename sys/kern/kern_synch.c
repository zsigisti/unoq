/*
 * Scheduler, sleep and wakeup.
 *
 * EEVDF (Earliest Eligible Virtual Deadline First; Stoica and
 * Abdel-Wahab, 1995), written from the paper and Linux's description of
 * it, with BORE's burst penalty on top.  One run queue for all CPUs,
 * under sched_lock.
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
 * The kernel is not preemptive: a running thread gives up the CPU only
 * by sleeping, or at userret() when a better thread is waiting (its
 * request ran out at a clock tick, or a wakeup preempted it).  A CPU is
 * asked to reschedule by an IPI, which takes effect at its next return
 * to user mode.  The clock ticks at 1000 Hz (1 ms), so a 3 ms slice is
 * enforced to within a tick.
 * sched_lock is held across cpu_switchto() and released by whichever
 * thread runs next (see sched_trampoline_unlock for new threads).
 */
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/witness.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/glockstat.h>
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

struct spinlock		sched_lock;
int			nowake;		/* tsleep ident nobody wakes: a pure sleep */
static TAILQ_HEAD(prochead, proc) runq = TAILQ_HEAD_INITIALIZER(runq);
static volatile int	nrunq;		/* threads on runq (not running) */
static TAILQ_HEAD(, proc) sleepq = TAILQ_HEAD_INITIALIZER(sleepq);
int			sched_bore = 1;	/* kern.1002 (KERN_SCHED_BORE) */

/* ---- giant lock ---- */

static volatile uint32_t biglock;
static int		 biglock_owner = -1;
static int		 biglock_depth;
static volatile unsigned long biglock_gen;	/* acquisitions, for the watch */

/*
 * Hang report, from hardclock on CPU 0: the giant lock held by the same
 * CPU for 5 s means something spins with it.  Printed once per stretch.
 */
void
biglock_watch(void)
{
	static unsigned long last = ~0UL;
	static int reported;
	static uint64_t since;
	int o = biglock_owner;
	unsigned long g = biglock_gen;

	/* same acquisition still held: back-to-back syscalls do not count */
	if (o < 0 || g != last) {
		last = g;
		since = ticks;
		reported = 0;
		return;
	}
	if (reported == 1 && ticks - since >= 15 * (uint64_t)hz &&
	    cmdline_get("panic") && strcmp(cmdline_get("panic"), "reboot") == 0) {
		reported = 2;
		printf("hang: still held after 15 s, resetting (panic=reboot)\n");
		cpu_reset();
	}
	if (reported || ticks - since < 5 * (uint64_t)hz)
		return;
	reported = 1;
	printf("\nhang: giant lock held by cpu%d for 5 s (depth %d)\n", o,
	    biglock_depth);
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

/*
 * Statistics (sys/glockstat.h, sysctl kern.1000).  Always on: every
 * field is written only by the lock holder, so they cost two counter
 * reads and a few stores per outermost hold, no atomics.
 */
static struct glockstat	gls;
static uint64_t		gls_t0;		/* counter when the hold began */
static uint64_t		gls_top_min;	/* smallest gt_max in a full table */
static int		gls_top_full;

extern const int nsysent;
extern const char *const syscallnames[];
static const char *const gls_kind[] = {
	"?", "kthread", "fault", "user", "boot", "linux"
};

static inline uint64_t
gls_now(void)
{
	return READ_SPECIALREG(cntvct_el0);
}

static int
gls_site(struct proc *p)
{
	if (p == NULL || p == curcpu()->ci_idleproc)
		return GLS_SITE_BOOT;
	if (p->p_flag & P_SYSTEM)
		return GLS_SITE_KTHREAD;
	if (p->p_glsite > 0)
		return p->p_glsite - 1;
	if (p->p_glsite == P_GLSITE_FAULT)
		return GLS_SITE_FAULT;
	if (p->p_glsite == P_GLSITE_LINUX)
		return GLS_SITE_LINUX;
	return GLS_SITE_USER;
}

/* a hold longer than the shortest one in the table: keep it */
static void
gls_top_update(uint64_t hold)
{
	struct proc *p = curproc;
	int site = gls_site(p), tid = p ? p->p_tid : -1, slot = -1;
	struct glockstat_top *t;

	/* syscalls and faults are one site each; threads are their own */
	for (int i = 0; i < GLS_NTOP; i++) {
		t = &gls.gs_top[i];
		if (t->gt_count == 0) {
			if (slot < 0)
				slot = i;
			continue;
		}
		if (t->gt_site == site && (site >= 0 ||
		    site == GLS_SITE_FAULT || site == GLS_SITE_LINUX ||
		    t->gt_tid == tid)) {
			slot = i;
			break;
		}
	}
	if (slot < 0) {		/* full: replace the shortest */
		slot = 0;
		for (int i = 1; i < GLS_NTOP; i++)
			if (gls.gs_top[i].gt_max < gls.gs_top[slot].gt_max)
				slot = i;
		gls.gs_top[slot].gt_max = 0;
		gls.gs_top[slot].gt_count = 0;
	}
	t = &gls.gs_top[slot];
	t->gt_count++;
	t->gt_site = site;
	t->gt_tid = tid;
	if (hold > t->gt_max) {
		t->gt_max = hold;
		strlcpy(t->gt_what, site >= 0 && site < nsysent ?
		    syscallnames[site] :
		    gls_kind[site < 0 && -site < 6 ? -site : 0],
		    sizeof(t->gt_what));
		if (p && p->p_p)
			strlcpy(t->gt_comm, p->p_p->ps_comm, sizeof(t->gt_comm));
		else
			strlcpy(t->gt_comm, "-", sizeof(t->gt_comm));
	}
	gls_top_full = 1;
	gls_top_min = ~0ULL;
	for (int i = 0; i < GLS_NTOP; i++) {
		if (gls.gs_top[i].gt_count == 0)
			gls_top_full = 0;
		else if (gls.gs_top[i].gt_max < gls_top_min)
			gls_top_min = gls.gs_top[i].gt_max;
	}
}

/* the outermost hold ends; still holding the lock */
static void
gls_release(void)
{
	uint64_t hold = gls_now() - gls_t0;
	int b = hold ? 63 - __builtin_clzll(hold) : 0;

	gls.gs_hold += hold;
	if (hold > gls.gs_hold_max)
		gls.gs_hold_max = hold;
	gls.gs_hist[b < GLS_NHIST ? b : GLS_NHIST - 1]++;
	if (!gls_top_full || hold > gls_top_min)
		gls_top_update(hold);
}

/* a syscall ran under the giant lock (caller holds it) */
void
glockstat_syscall_locked(void)
{
	gls.gs_sys_locked++;
}

/*
 * Syscalls that ran without the giant lock: per CPU, a cache line
 * each, so the lock-free path shares no written memory between CPUs.
 */
static struct {
	uint64_t	n;
} __attribute__((aligned(64))) gls_unlocked[MAXCPUS];
static uint64_t	gls_unlocked_base[MAXCPUS];	/* at the last reset */

void
glockstat_syscall_unlocked(void)
{
	gls_unlocked[cpu_number()].n++;		/* interrupts can't touch it */
}

/* kern.1000: read the statistics; a write (root) resets them */
int
glockstat_sysctl(struct proc *p, void *uold, size_t *oldlenp, void *unew,
    size_t newlen)
{
	struct glockstat *s;
	uint64_t f = READ_SPECIALREG(cntfrq_el0);
	int err = 0;

	KASSERT(KERNEL_LOCKED());
	if (unew != NULL && newlen > 0) {
		if ((err = suser(p)) != 0)
			return err;
		memset(&gls, 0, sizeof(gls));
		for (int i = 0; i < MAXCPUS; i++)
			gls_unlocked_base[i] = gls_unlocked[i].n;
		gls.gs_since = gls_now();
		gls_top_full = 0;
		gls_top_min = 0;
	}
	if (uold == NULL) {
		*oldlenp = sizeof(*s);
		return 0;
	}
	if (*oldlenp < sizeof(*s)) {
		*oldlenp = sizeof(*s);
		return ENOMEM;
	}
	/* snapshot under the lock, then copy out (which may fault) */
	s = malloc(sizeof(*s), M_TEMP, M_WAITOK);
	*s = gls;
	s->gs_version = GLOCKSTAT_VERSION;
	s->gs_ncpu = ncpus;
	s->gs_freq = f;
	s->gs_now = gls_now();
	for (int i = 0; i < MAXCPUS; i++)	/* racy reads, fine for a count */
		s->gs_sys_unlocked += __atomic_load_n(&gls_unlocked[i].n,
		    __ATOMIC_RELAXED) - gls_unlocked_base[i];
	err = copyout(s, uold, sizeof(*s));
	free(s, M_TEMP, sizeof(*s));
	*oldlenp = sizeof(*s);
	return err;
}

/*
 * The giant lock must not be taken in interrupt context: it is
 * recursive per CPU, so a handler interrupting this CPU's holder would
 * "get" it in the middle of the holder's update, and a holder on
 * another CPU may be spinning for a mutex the handler's CPU holds.
 * Report it (once, plus a count in kern.1000) rather than panic, so a
 * board-only path shows up in the log instead of a reset.
 */
static void
gls_intr_check(void *pc)
{
	static int reported;

	if (__atomic_exchange_n(&reported, 1, __ATOMIC_RELAXED) == 0)
		printf("glock: KERNEL_LOCK in interrupt context on cpu%d "
		    "from %p\n", cpu_number(), pc);
}

void
KERNEL_LOCK(void)
{
	int me = cpu_number();
	uint64_t t;
	int inintr = curcpu()->ci_idepth != 0;

	if (inintr)
		gls_intr_check(__builtin_return_address(0));
	WITNESS_ACQ(WIT_GIANT, &biglock, NULL, 0);
	if (biglock_owner == me) {
		biglock_depth++;
		if (inintr && gls.gs_intr++ == 0)
			gls.gs_intr_pc = (uint64_t)__builtin_return_address(0);
		return;
	}
	if (__atomic_exchange_n(&biglock, 1, __ATOMIC_ACQUIRE)) {
		uint64_t s = gls_now();

		do
			while (biglock)
				__asm volatile("yield");
		while (__atomic_exchange_n(&biglock, 1, __ATOMIC_ACQUIRE));
		t = gls_now();
		gls.gs_contended++;
		gls.gs_spin += t - s;
		if (t - s > gls.gs_spin_max)
			gls.gs_spin_max = t - s;
	} else
		t = gls_now();
	biglock_owner = me;
	biglock_depth = 1;
	biglock_gen++;
	gls.gs_acquire++;
	gls_t0 = t;
	if (inintr && gls.gs_intr++ == 0)
		gls.gs_intr_pc = (uint64_t)__builtin_return_address(0);
}

void
KERNEL_UNLOCK(void)
{
	KASSERT(biglock_owner == cpu_number());
	WITNESS_REL(WIT_GIANT, &biglock);
	if (--biglock_depth == 0) {
		gls_release();
		biglock_owner = -1;
		__atomic_store_n(&biglock, 0, __ATOMIC_RELEASE);
	}
}

int
KERNEL_LOCKED(void)
{
	return biglock_owner == cpu_number();
}

int
kernel_lock_release_all(void)
{
	int d;

	if (biglock_owner != cpu_number())
		return 0;
	d = biglock_depth;
	WITNESS_REL_ALL(WIT_GIANT, &biglock);
	gls_release();
	biglock_depth = 0;
	biglock_owner = -1;
	__atomic_store_n(&biglock, 0, __ATOMIC_RELEASE);
	return d;
}

void
kernel_lock_reacquire(int depth)
{
	if (depth == 0)
		return;
	KERNEL_LOCK();
	biglock_depth = depth;
	for (int i = 1; i < depth; i++)	/* witness: one hold per level */
		WITNESS_ACQ(WIT_GIANT, &biglock, NULL, 1);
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

/*
 * V = vbase + vsum / vload over every runnable thread (p_onrq: queued or
 * running).  Keys are kept relative to vbase, which the clock moves to V,
 * so the weighted sum stays small.  All under sched_lock.
 */
static uint64_t	vbase;
static int64_t	vsum;			/* sum of weight * (v - vbase) */
static int64_t	vload;			/* sum of weights */

void
sched_init(void)
{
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
	p->p_lagweight = p->p_weight;
	avg_sub(p);
	p->p_onrq = 0;
}

/*
 * p becomes runnable: placed at V - lag.  Adding p moves V towards p, so
 * the lag is scaled by (W + w)/W first, which leaves p with the lag it
 * had once it is in (Linux does the same).
 */
static void
enqueue_entity(struct proc *p)
{
	uint64_t V = avg_vruntime();
	int64_t lag = p->p_vlag;

	p->p_weight = calc_weight(p);
	if (p->p_lagweight && p->p_lagweight != p->p_weight)
		lag = lag * (int64_t)p->p_lagweight / (int64_t)p->p_weight;
	if (vload)
		lag = lag * (vload + p->p_weight) / vload;
	p->p_vruntime = V - lag;
	p->p_deadline = p->p_vruntime + vtime(p, SCHED_SLICE_NS);
	avg_add(p);
	p->p_onrq = 1;
}

/* nice(1)/renice(8): new nice for every thread of pr (giant lock held) */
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
 * whose thread has the latest deadline is asked to reschedule.
 * sched_lock held.
 */
void
sched_add(struct proc *p)
{
	struct cpu_info *self = curcpu(), *target = NULL;

	if (!p->p_onrq)
		enqueue_entity(p);
	p->p_stat = SRUN;
	runq_insert(p);
	for (int i = 0; i < ncpus; i++) {
		struct cpu_info *ci = &cpu_info[i];
		struct proc *c = ci->ci_curproc;
		if (!(ci->ci_flags & CPUF_RUNNING))
			continue;
		if (c == NULL || c == ci->ci_idleproc) {
			if (ci != self)
				intr_send_ipi(i, IPI_RESCHED);
			else
				ci->ci_want_resched = 1;
			return;
		}
		if (before(p->p_deadline, c->p_deadline) && (target == NULL ||
		    before(target->ci_curproc->p_deadline, c->p_deadline)))
			target = ci;
	}
	if (target && eligible(p)) {
		if (target == self)
			target->ci_want_resched = 1;
		else
			intr_send_ipi(target->ci_cpuid, IPI_RESCHED);
	}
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

/* Return to user mode: give the CPU up if asked to.  Called by userret(). */
void
sched_userret(struct proc *p)
{
	if (curcpu()->ci_want_resched)
		preempt();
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
	uint32_t nrun;

	spin_lock(&sched_lock);
	nrun = nrunq;
	for (int i = 0; i < ncpus; i++)
		if ((cpu_info[i].ci_flags & CPUF_RUNNING) &&
		    cpu_info[i].ci_curproc != cpu_info[i].ci_idleproc)
			nrun++;
	spin_unlock(&sched_lock);
	nrun--;				/* not ourselves */
	for (int i = 0; i < 3; i++)
		sched_loadavg[i] = (cexp[i] * sched_loadavg[i] +
		    nrun * FSCALE * (FSCALE - cexp[i])) >> FSHIFT;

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
}

void
sched_trampoline_unlock(void)
{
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
	uint64_t now = nsecuptime();

	KASSERT(spin_held(&sched_lock));
	if (old != ci->ci_idleproc && old->p_stat != SRUN) {
		update_curr(old, now);
		if (old->p_stat == SSLEEP || old->p_stat == SSTOP)
			bore_burst_end(old);
		if (old->p_onrq)
			dequeue_entity(old);
	}
	new = runq_pick();
	if (new != NULL)
		runq_remove(new);
	else
		new = ci->ci_idleproc;
	ci->ci_want_resched = 0;
	new->p_exec_start = now;
	if (new == old) {
		old->p_stat = SONPROC;
		return;
	}
	cpu_switchto(old, new);
	/* back on old; still holding sched_lock (taken by whoever switched to us) */
}

/* Put curproc back on the run queue and switch; skip: as sched_yield(2) */
static void
requeue_switch(int skip)
{
	struct proc *p = curproc;
	int depth = kernel_lock_release_all();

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
	kernel_lock_reacquire(depth);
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
		for (q = TAILQ_FIRST(&sleepq); q; q = nq) {
			nq = TAILQ_NEXT(q, p_runq);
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

int
tsleep(const volatile void *chan, int pri, const char *wmesg, int timo)
{
	return sleep_interlocked(chan, pri, wmesg, timo, NULL, NULL);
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
	struct proc *p = curproc;
	int depth, err = 0;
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
			goto signalled_unlock;
	}
	/*
	 * Get on the sleep queue before letting go of the giant lock: the
	 * caller checked its condition under that lock, and a wakeup() from
	 * another CPU in between would otherwise find nobody to wake and be
	 * lost (sleeps without a timeout then hang for good).  Releasing the
	 * giant lock is a plain store, fine under sched_lock.
	 */
	spin_lock(&sched_lock);
	/*
	 * A signal, stop or single-threading posted since the check: the
	 * poster changed it before taking sched_lock, so it is visible here,
	 * and anything later finds us asleep and wakes us.  sigwait's
	 * diverted (blocked) signals count too.
	 */
	if ((pri & PCATCH) && (((p->p_siglist | p->p_p->ps_siglist) &
	    (~p->p_sigmask | p->p_sigdivert)) ||
	    (p->p_p->ps_flags & PS_STOPPED) ||
	    (p->p_p->ps_single != NULL && p->p_p->ps_single != p))) {
		spin_unlock(&sched_lock);
		if (unlock != NULL) {
			/* the interlock goes first; the caller rechecks */
			daif = unlock(arg);
			if (daif != INTR_KEEP)
				intr_restore(daif);
			return sleep_signal_check(p);
		}
		if ((err = sleep_signal_check(p)) != 0)
			goto signalled_unlock;
		spin_lock(&sched_lock);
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
	TAILQ_INSERT_TAIL(&sleepq, p, p_runq);
	if (unlock)
		daif = unlock(arg);
	depth = kernel_lock_release_all();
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
	kernel_lock_reacquire(depth);
	if (err)
		return err;
	if ((pri & PCATCH) && (err = sleep_signal_check(p)) != 0)
		return err;
	return 0;

signalled_unlock:
	/* a signal arrived before we slept: still give up the interlock */
	if (unlock) {
		daif = unlock(arg);
		if (daif != INTR_KEEP)
			intr_restore(daif);
	}
	return err;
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
	for (q = TAILQ_FIRST(&sleepq); q; q = nq) {
		nq = TAILQ_NEXT(q, p_runq);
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
	TAILQ_REMOVE(&sleepq, p, p_runq);
	p->p_wchan = NULL;
	if (p->p_stat == SSLEEP)
		sched_add(p);
}

/*
 * poll/select sleep on selchan; any wakeup may have made a descriptor
 * ready, so they are woken too and re-scan (cheap on a small system).
 */
int selchan;
volatile u_int selgen;		/* bumped by every wakeup (see selsnap) */

/* wakeup() for callers already holding sched_lock (sleep interlocks) */
void
wakeup_locked(const volatile void *chan)
{
	struct proc *p, *np;

	selgen++;		/* under sched_lock */
	for (p = TAILQ_FIRST(&sleepq); p; p = np) {
		np = TAILQ_NEXT(p, p_runq);
		if (p->p_wchan == chan || p->p_wchan == &selchan)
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
	TAILQ_FOREACH(p, &sleepq, p_runq)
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

void
sched_idle(void)
{
	struct cpu_info *ci = curcpu();

	for (;;) {
		intr_enable();
		spin_lock(&sched_lock);
		if (nrunq) {
			mi_switch();
			spin_unlock(&sched_lock);
			continue;
		}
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
		if (!ci->ci_want_resched)
			wfi();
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
