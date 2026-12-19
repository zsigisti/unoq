/*
 * Scheduler, sleep and wakeup.
 *
 * One global run queue under sched_lock, round-robin with a 50 ms
 * quantum.  The kernel is not preemptive: a running thread gives up the
 * CPU only by sleeping, or at userret() when its quantum expired.
 * sched_lock is held across cpu_switchto() and released by whichever
 * thread runs next (see sched_trampoline_unlock for new threads).
 */
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/glockstat.h>
#include <machine/cpu.h>
#include <machine/cpufunc.h>
#include <machine/intr.h>

#define QUANTUM		5		/* ticks */

int	agtimer_poll(void);
void	led_rgb(int, int, int);

struct spinlock		sched_lock;
int			nowake;		/* tsleep ident nobody wakes: a pure sleep */
static TAILQ_HEAD(, proc) runq = TAILQ_HEAD_INITIALIZER(runq);
static TAILQ_HEAD(, proc) sleepq = TAILQ_HEAD_INITIALIZER(sleepq);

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
}

/* ---- run queue ---- */

void
sched_init(void)
{
}

/* sched_lock held */
void
sched_add(struct proc *p)
{
	p->p_stat = SRUN;
	TAILQ_INSERT_TAIL(&runq, p, p_runq);
	/* kick an idle CPU */
	for (int i = 0; i < ncpus; i++) {
		struct cpu_info *ci = &cpu_info[i];
		if (ci != curcpu() && ci->ci_curproc == ci->ci_idleproc &&
		    (ci->ci_flags & CPUF_RUNNING)) {
			intr_send_ipi(i, IPI_RESCHED);
			break;
		}
	}
}

void
sched_trampoline_unlock(void)
{
	spin_unlock(&sched_lock);
}

/*
 * Give up the CPU.  Caller holds sched_lock and has set curproc's state
 * (SRUN and queued, SSLEEP, SSTOP, SZOMB...).
 */
void
mi_switch(void)
{
	struct cpu_info *ci = curcpu();
	struct proc *old = ci->ci_curproc, *new;

	KASSERT(spin_held(&sched_lock));
	new = TAILQ_FIRST(&runq);
	if (new)
		TAILQ_REMOVE(&runq, new, p_runq);
	else
		new = ci->ci_idleproc;
	ci->ci_want_resched = 0;
	if (new == old) {
		old->p_stat = SONPROC;
		return;
	}
	new->p_slice = QUANTUM;
	cpu_switchto(old, new);
	/* back on old; still holding sched_lock (taken by whoever switched to us) */
}

void
yield(void)
{
	struct proc *p = curproc;
	int depth = kernel_lock_release_all();

	spin_lock(&sched_lock);
	if (p != curcpu()->ci_idleproc)
		sched_add(p);
	mi_switch();
	spin_unlock(&sched_lock);
	kernel_lock_reacquire(depth);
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
	if (p && p != ci->ci_idleproc && --p->p_slice <= 0)
		ci->ci_want_resched = 1;
	if (p == ci->ci_idleproc)
		ci->ci_idle_ticks++;

	if (ci->ci_cpuid != 0)
		return;
	/* sleep timeouts */
	spin_lock(&sched_lock);
	for (q = TAILQ_FIRST(&sleepq); q; q = nq) {
		nq = TAILQ_NEXT(q, p_runq);
		if (q->p_sleepend && q->p_sleepend <= ticks) {
			q->p_slptimeo = 1;
			wake(q);	/* a stopped sleeper stays stopped */
		}
	}
	if (TAILQ_FIRST(&runq) && ci->ci_curproc == ci->ci_idleproc)
		ci->ci_want_resched = 1;
	spin_unlock(&sched_lock);
}

/* ---- sleep / wakeup ---- */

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
	if (pri & PCATCH) {
		/* check before sleeping so a pending signal is not lost */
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
	if ((pri & PCATCH) && ((p->p_siglist | p->p_p->ps_siglist) &
	    ~p->p_sigmask)) {
		spin_unlock(&sched_lock);
		if ((err = sleep_signal_check(p)) != 0)
			goto signalled_unlock;
		spin_lock(&sched_lock);
	}
	p->p_wchan = chan;
	p->p_wmesg = wmesg;
	p->p_slptimeo = 0;
	p->p_sleepend = timo ? ticks + timo : 0;
	if (pri & PCATCH)
		p->p_flag |= P_SINTR;
	else
		p->p_flag &= ~P_SINTR;
	p->p_stat = SSLEEP;
	TAILQ_INSERT_TAIL(&sleepq, p, p_runq);
	if (unlock)
		daif = unlock(arg);
	depth = kernel_lock_release_all();
	mi_switch();
	p->p_flag &= ~P_SINTR;
	p->p_wchan = NULL;
	p->p_sleepend = 0;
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

/* wakeup() for callers already holding sched_lock (sleep interlocks) */
void
wakeup_locked(const volatile void *chan)
{
	struct proc *p, *np;

	for (p = TAILQ_FIRST(&sleepq); p; p = np) {
		np = TAILQ_NEXT(p, p_runq);
		if (p->p_wchan == chan || p->p_wchan == &selchan)
			wake(p);
	}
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
		if (TAILQ_FIRST(&runq)) {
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
