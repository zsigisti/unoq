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

static int	phys_irq = -1;
unsigned	agtimer_virt_irqs, agtimer_phys_irqs, agtimer_soft_ticks;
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
