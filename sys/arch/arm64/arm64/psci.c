/* PSCI 0.2+: CPU_ON, SYSTEM_RESET, SYSTEM_OFF via SMC or HVC. */
#include <sys/systm.h>
#include <machine/cpufunc.h>
#include <dev/ofw/fdt.h>
#include <dev/ofw/openfirm.h>
#include <machine/cpu.h>
#include <machine/intr.h>

extern int	ncpus;

#define PSCI_VERSION		0x84000000
#define PSCI_CPU_ON		0xc4000003
#define PSCI_SYSTEM_OFF		0x84000008
#define PSCI_SYSTEM_RESET	0x84000009

static int use_hvc = -1;

static int64_t
psci_call(uint64_t fn, uint64_t a1, uint64_t a2, uint64_t a3)
{
	register uint64_t x0 __asm("x0") = fn;
	register uint64_t x1 __asm("x1") = a1;
	register uint64_t x2 __asm("x2") = a2;
	register uint64_t x3 __asm("x3") = a3;

	/* SMCCC 1.0: the callee may corrupt x1-x17, not just x0. */
	if (use_hvc)
		__asm volatile("hvc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
		    : : "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12",
		    "x13", "x14", "x15", "x16", "x17", "memory");
	else
		__asm volatile("smc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
		    : : "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12",
		    "x13", "x14", "x15", "x16", "x17", "memory");
	return (int64_t)x0;
}

void
psci_init(void)
{
	char method[8] = "";
	int node = fdt_find_compatible("arm,psci-1.0");

	if (node <= 0)
		node = fdt_find_compatible("arm,psci-0.2");
	if (node <= 0)
		node = fdt_find_compatible("arm,psci");
	if (node > 0)
		OF_getprop(node, "method", method, sizeof(method));
	use_hvc = strcmp(method, "hvc") == 0;
	if (node > 0) {
		int64_t v = psci_call(PSCI_VERSION, 0, 0, 0);
		printf("psci0: PSCI %lld.%lld via %s\n", v >> 16, v & 0xffff,
		    use_hvc ? "hvc" : "smc");
	}
}

int
psci_uses_hvc(void)
{
	return use_hvc;
}

int
psci_cpu_on(uint64_t mpidr, paddr_t entry, uint64_t ctx)
{
	return (int)psci_call(PSCI_CPU_ON, mpidr, entry, ctx);
}

/*
 * Board hooks: cpu_reset_prepare runs first (QCM2290: crash-dump mode
 * off), cpu_reset_arm arms a short watchdog bite as a safety net in case
 * the firmware's SYSTEM_RESET never returns, cpu_reset_hook is the old
 * immediate watchdog-bite reset ("reset=wdog").
 */
void	(*cpu_reset_prepare)(void);
void	(*cpu_reset_arm)(int secs);
void	(*cpu_reset_hook)(void);
void	led_rgb(int, int, int);

/* Park the other CPUs the way Linux's smp_send_stop() does. */
void
cpu_stop_others(void)
{
	for (int i = 0; i < ncpus; i++)
		if (i != curcpu()->ci_cpuid &&
		    (cpu_info[i].ci_flags & CPUF_RUNNING))
			intr_send_ipi(i, IPI_HALT);
	delay(10000);
}

void
cpu_reset(void)
{
	const char *how = cmdline_get("reset");

	intr_disable();
	led_rgb(1, 1, 1);	/* white: reset requested */
	cpu_stop_others();
	if (cpu_reset_prepare)
		cpu_reset_prepare();
	if (how && strcmp(how, "wdog") == 0 && cpu_reset_hook)
		cpu_reset_hook();
	if (cpu_reset_arm)
		cpu_reset_arm(5);
	dsb_sy();
	psci_call(PSCI_SYSTEM_RESET, 0, 0, 0);
	/* Not reached unless the firmware refused; let the watchdog bite. */
	if (cpu_reset_hook)
		cpu_reset_hook();
	for (;;)
		wfi();
}

void
cpu_poweroff(void)
{
	psci_call(PSCI_SYSTEM_OFF, 0, 0, 0);
	for (;;)
		wfi();
}
