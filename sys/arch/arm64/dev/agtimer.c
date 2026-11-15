/* ARM generic timer, EL1 virtual timer (PPI 27 = INTID 27). */
#include <sys/systm.h>
#include <machine/cpufunc.h>
#include <machine/intr.h>
#include <machine/cpu.h>
#include <dev/ofw/fdt.h>
#include <dev/ofw/openfirm.h>

int		hz = 100;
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

static int
agtimer_intr(void *arg, struct trapframe *tf)
{
	(void)arg;
	arm_next();
	if (cpu_number() == 0)
		ticks++;
	hardclock(tf);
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
	intr_establish(timer_irq, IST_LEVEL, agtimer_intr, NULL, "clock");
	arm_next();
	printf("agtimer0: %llu Hz, tick %d Hz, irq %d\n", freq, hz, timer_irq);
}

void
agtimer_init_secondary(void)
{
	intr_enable_irq(timer_irq);
	arm_next();
}
