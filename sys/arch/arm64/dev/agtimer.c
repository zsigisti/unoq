/* ARM generic timer, EL1 virtual timer (PPI 27 = INTID 27). */
#include <sys/systm.h>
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
static int	timer_irq = 27;

void	hardclock(struct trapframe *);

uint64_t
nsecuptime(void)
{
	uint64_t c = READ_SPECIALREG(cntvct_el0);
	return (c / freq) * 1000000000ULL + (c % freq) * 1000000000ULL / freq;
}

void
delay(unsigned usec)
{
	uint64_t end = READ_SPECIALREG(cntvct_el0) + (uint64_t)usec * freq /
	    1000000;
	while (READ_SPECIALREG(cntvct_el0) < end)
		;
}

static void
arm_next(void)
{
	WRITE_SPECIALREG(cntv_tval_el0, interval);
	WRITE_SPECIALREG(cntv_ctl_el0, 1);
	isb();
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
		agtimer_virt_irqs++;
		arm_next();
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

void
agtimer_init(void)
{
	int node = fdt_find_compatible("arm,armv8-timer"), type = IST_LEVEL;

	freq = READ_SPECIALREG(cntfrq_el0);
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
	intr_enable_irq(timer_irq);
	arm_next();
}
