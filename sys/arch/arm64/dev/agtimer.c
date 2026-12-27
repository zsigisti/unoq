/* ARM generic timer, EL1 virtual timer (PPI 27 = INTID 27). */
#include <sys/systm.h>
#include <sys/proc.h>
#include <machine/cpufunc.h>
#include <machine/intr.h>
#include <machine/cpu.h>
#include <machine/frame.h>
#include <dev/ofw/fdt.h>
#include <dev/ofw/openfirm.h>

int		hz = 1000;		/* as Linux desktop/low-latency kernels */
int		tick_nsec = 1000000;	/* ns per tick, set from hz */
volatile uint64_t ticks;
static uint64_t	freq, interval;
uint64_t	cnt_mult;		/* counter * mult >> shift = ns */
int		cnt_shift;
static int	timer_irq = 27;

void	hardclock(struct trapframe *);
uint64_t sched_next_tick(void);
void	sched_loadskip(uint64_t);

uint64_t
nsecuptime(void)
{
	uint64_t c = READ_SPECIALREG(cntvct_el0);
	return (uint64_t)(((unsigned __int128)c * cnt_mult) >> cnt_shift);
}

void
delay(unsigned usec)
{
	uint64_t end = READ_SPECIALREG(cntvct_el0) + (uint64_t)usec * freq /
	    1000000;
	while (READ_SPECIALREG(cntvct_el0) < end)
		;
}

/*
 * Each CPU's virtual timer is programmed with an absolute compare value
 * (CVAL): the earlier of its next tick and its earliest exact sleep
 * deadline (tsleep_until).  The tick keeps its own schedule, so deadline
 * interrupts in between don't shift it.
 */
static uint64_t	next_tick[MAXCPUS];	/* counter value of the next tick */
static uint64_t	hr_next[MAXCPUS];	/* counter value, 0 none */
unsigned	agtimer_virt_irqs, agtimer_phys_irqs, agtimer_soft_ticks;

static uint64_t
ns_to_cnt(uint64_t ns)
{
	return (ns / 1000000000ULL) * freq +
	    (ns % 1000000000ULL) * freq / 1000000000ULL;
}

static void
program(int c)
{
	uint64_t cval = next_tick[c];

	if (hr_next[c] != 0 && hr_next[c] < cval)
		cval = hr_next[c];
	WRITE_SPECIALREG(cntv_cval_el0, cval);
	WRITE_SPECIALREG(cntv_ctl_el0, 1);
	isb();
}

static void
arm_next(void)
{
	int c = cpu_number();

	next_tick[c] = READ_SPECIALREG(cntvct_el0) + interval;
	program(c);
}

/* tsleep_until, under sched_lock: make sure this CPU fires by deadline */
void
agtimer_hr_arm(uint64_t deadline_ns)
{
	int c = cpu_number();
	uint64_t cnt = ns_to_cnt(deadline_ns);

	if (interval == 0)
		return;
	if (hr_next[c] == 0 || cnt < hr_next[c]) {
		hr_next[c] = cnt;
		program(c);
	}
}

/*
 * Idle CPUs take no ticks.  `ticks' and everything that waits for a tick
 * (timeout(9), tsleep, the watchdog) are CPU 0's work, so:
 *
 *  - Any other CPU stops its tick while it is idle, and only counts, when
 *    it wakes, the ticks it has slept through.
 *  - CPU 0 skips ticks only while all the others are idle, up to the next
 *    one with something to do (sched_next_tick; a second at most).
 *  - A CPU that leaves idle meanwhile brings `ticks' up to date before it
 *    does anything else, and wakes CPU 0, which then ticks again.
 *
 * ci_idle and tick_off are each written before the other is read, so when
 * a CPU wakes just as CPU 0 goes to sleep, one of them notices.
 */
static volatile int	tick_off;	/* CPU 0 is skipping ticks */
static int		cpu_off[MAXCPUS];	/* this CPU's tick is stopped */
static struct spinlock	tick_lock;	/* ticks, next_tick[0] while tick_off */
static uint32_t		idle_seq[MAXCPUS];	/* odd: cpu is counting */

/* Ticks CPU c has slept through; the next one is in the future again. */
static uint64_t
slept(int c, uint64_t now)
{
	uint64_t n;

	if (now < next_tick[c])
		return 0;
	n = (now - next_tick[c]) / interval + 1;
	next_tick[c] += n * interval;
	return n;
}

static void
count_idle(struct cpu_info *ci, uint64_t n)
{
	ci->ci_ticks += n;
	ci->ci_idle_ticks += n;
	ci->ci_cp_time[5] += n;		/* CP_IDLE */
}

/*
 * Bring `ticks' up to date while CPU 0 skips.  The last tick is left due,
 * for CPU 0 to take as an ordinary one, with all that hardclock does.
 */
static void
tick_catchup(uint64_t now)
{
	uint64_t n = slept(0, now);

	if (n == 0)
		return;
	next_tick[0] -= interval;
	ticks += n - 1;
	count_idle(&cpu_info[0], n - 1);
	sched_loadskip(n - 1);
}

/* About to wait for an interrupt; interrupts are off. */
void
agtimer_idle_enter(void)
{
	static int keep = -1;
	int c = cpu_number();
	uint64_t cval = 0, until;

	if (keep < 0)
		keep = cmdline_get("idletick") != NULL;
	if (keep || agtimer_virt_irqs == 0 || interval == 0)
		return;
	__atomic_store_n(&curcpu()->ci_idle, 1, __ATOMIC_SEQ_CST);
	if (c == 0) {
		__atomic_store_n(&tick_off, 1, __ATOMIC_SEQ_CST);
		__atomic_thread_fence(__ATOMIC_SEQ_CST);
		until = 1;
		for (int i = 1; i < ncpus; i++)
			if ((cpu_info[i].ci_flags & CPUF_RUNNING) &&
			    !__atomic_load_n(&cpu_info[i].ci_idle,
			    __ATOMIC_SEQ_CST))
				until = 0;
		/* only now: what they set up before going idle counts */
		if (until)
			until = sched_next_tick();
		spin_lock(&tick_lock);
		if (until <= ticks + 1) {
			tick_catchup(READ_SPECIALREG(cntvct_el0));
			__atomic_store_n(&tick_off, 0, __ATOMIC_SEQ_CST);
			spin_unlock(&tick_lock);
			return;
		}
		cval = next_tick[0] + (until - ticks - 1) * interval;
		spin_unlock(&tick_lock);
	}
	cpu_off[c] = 1;
	if (hr_next[c] != 0 && (cval == 0 || hr_next[c] < cval))
		cval = hr_next[c];
	if (cval != 0)
		WRITE_SPECIALREG(cntv_cval_el0, cval);
	WRITE_SPECIALREG(cntv_ctl_el0, cval != 0);
	isb();
}

/* Woken, interrupts still off: nothing has run on this CPU yet. */
void
agtimer_idle_exit(void)
{
	int c = cpu_number();
	uint64_t now;

	__atomic_store_n(&curcpu()->ci_idle, 0, __ATOMIC_SEQ_CST);
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	if (c != 0 && __atomic_load_n(&tick_off, __ATOMIC_SEQ_CST)) {
		spin_lock(&tick_lock);
		if (tick_off) {
			tick_catchup(READ_SPECIALREG(cntvct_el0));
			intr_send_ipi(0, IPI_RESCHED);
		}
		spin_unlock(&tick_lock);
	}
	if (!cpu_off[c])
		return;
	now = READ_SPECIALREG(cntvct_el0);
	if (c == 0) {
		cpu_off[c] = 0;
		spin_lock(&tick_lock);
		tick_catchup(now);
		__atomic_store_n(&tick_off, 0, __ATOMIC_SEQ_CST);
		spin_unlock(&tick_lock);
	} else {
		__atomic_fetch_add(&idle_seq[c], 1, __ATOMIC_ACQ_REL);
		cpu_off[c] = 0;
		count_idle(curcpu(), slept(c, now));
		__atomic_fetch_add(&idle_seq[c], 1, __ATOMIC_RELEASE);
	}
	program(c);
}

/*
 * CPU c's time by state (kern.cp_time order), with the ticks it is
 * sleeping through right now.  CPU 0 owes none: whoever asks has made it
 * catch up (agtimer_idle_exit), or is CPU 0.
 */
void
cpu_times(int c, uint64_t t[6])
{
	struct cpu_info *ci = &cpu_info[c];
	uint32_t seq;
	uint64_t now, next;

	do {
		while ((seq = __atomic_load_n(&idle_seq[c],
		    __ATOMIC_ACQUIRE)) & 1)
			;
		for (int j = 0; j < 6; j++)
			t[j] = ci->ci_cp_time[j];
		next = next_tick[c];
		now = READ_SPECIALREG(cntvct_el0);
		if (c != 0 && cpu_off[c] && now >= next)
			t[5] += (now - next) / interval + 1;
		__atomic_thread_fence(__ATOMIC_ACQUIRE);
	} while (seq != __atomic_load_n(&idle_seq[c], __ATOMIC_RELAXED));
}

static int	phys_irq = -1;
static uint64_t	last_tick_cnt;

static int
agtimer_intr(void *arg, struct trapframe *tf)
{
	if (arg) {
		/* physical timer: only a probe; keep the virtual one as tick */
		agtimer_phys_irqs++;
		WRITE_SPECIALREG(cntp_ctl_el0, 2);	/* mask it again */
		isb();
		if (agtimer_virt_irqs)
			return 1;
		WRITE_SPECIALREG(cntp_tval_el0, interval);
		WRITE_SPECIALREG(cntp_ctl_el0, 1);
		isb();
	} else {
		int c = cpu_number();
		uint64_t now = READ_SPECIALREG(cntvct_el0);

		agtimer_virt_irqs++;
		if (hr_next[c] != 0 && now >= hr_next[c]) {
			uint64_t n = sched_hrexpire(nsecuptime(), c);
			hr_next[c] = n ? ns_to_cnt(n) : 0;
		}
		if (now < next_tick[c]) {	/* only a deadline was due */
			program(c);
			return 1;
		}
		next_tick[c] += interval;
		if (next_tick[c] <= now)	/* fell behind: no burst */
			next_tick[c] = now + interval;
		program(c);
	}
	last_tick_cnt = READ_SPECIALREG(cntvct_el0);
	if (cpu_number() == 0)
		ticks++;
	hardclock(tf);
	return 1;
}

/*
 * Called from the idle loop.  If no timer interrupt is arriving, run the
 * clock from the counter instead, so timeouts, autoreboot and the
 * watchdog still work (and the reason gets logged).
 */
int
agtimer_poll(void)
{
	static struct trapframe fake;	/* kernel-mode frame for hardclock */
	static int warned;
	uint64_t now = READ_SPECIALREG(cntvct_el0);

	/*
	 * Only a machine whose timer interrupt never arrived (as on the
	 * UNO Q before the GIC fix) falls back; a busy machine that merely
	 * missed a few ticks must not double-count them.
	 */
	if (agtimer_virt_irqs || agtimer_phys_irqs || interval == 0 ||
	    now - last_tick_cnt < (uint64_t)hz * interval)
		return agtimer_soft_ticks != 0;
	if (!warned) {
		warned = 1;
		printf("agtimer: no timer interrupt (virt %u, phys %u); "
		    "polling the counter\n", agtimer_virt_irqs,
		    agtimer_phys_irqs);
	}
	fake.tf_spsr = 0x5;
	while (now - last_tick_cnt >= interval) {
		last_tick_cnt += interval;
		agtimer_soft_ticks++;
		ticks++;
		uint64_t s = intr_disable();
		hardclock(&fake);
		intr_restore(s);
	}
	return 1;
}

/* programs read the counter themselves (kern_time.c, tk_page) */
static void
user_counter(void)
{
	WRITE_SPECIALREG(cntkctl_el1, READ_SPECIALREG(cntkctl_el1) | 2);
	isb();
}

void
agtimer_init(void)
{
	int node = fdt_find_compatible("arm,armv8-timer"), type = IST_LEVEL;

	freq = READ_SPECIALREG(cntfrq_el0);
	/* 10^9 / freq to as many bits as fit: exact to the ns for centuries */
	if (freq != 0) {
		uint64_t q = 1000000000 / freq, r = 1000000000 % freq;

		for (cnt_shift = 0; cnt_shift < 57 && !(q >> 63); cnt_shift++) {
			q <<= 1;
			r <<= 1;
			if (r >= freq) {
				r -= freq;
				q++;
			}
		}
		cnt_mult = q;
	}
	user_counter();
	if (node > 0) {
		/* interrupts: secure-phys, phys, virt, hyp */
		int irq = fdt_intr_decode(node, 2, &type);
		if (irq > 0)
			timer_irq = irq;
	}
	interval = freq / hz;
	tick_nsec = 1000000000 / hz;
	last_tick_cnt = READ_SPECIALREG(cntvct_el0);
	intr_establish(timer_irq, IST_LEVEL, agtimer_intr, NULL, "clock");
	arm_next();
	if (node > 0 && (phys_irq = fdt_intr_decode(node, 1, &type)) > 0 &&
	    phys_irq != timer_irq) {
		/* also arm the physical timer, to learn which one this
		 * firmware actually delivers */
		intr_establish(phys_irq, IST_LEVEL, agtimer_intr, (void *)1,
		    "clock-phys");
		WRITE_SPECIALREG(cntp_tval_el0, interval);
		WRITE_SPECIALREG(cntp_ctl_el0, 1);
		isb();
	}
	printf("agtimer0: %llu Hz, tick %d Hz, irq %d\n", freq, hz, timer_irq);
}

void
agtimer_init_secondary(void)
{
	user_counter();
	intr_enable_irq(timer_irq);
	arm_next();
}
