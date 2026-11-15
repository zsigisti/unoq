/* PSCI 0.2+: CPU_ON, SYSTEM_RESET, SYSTEM_OFF via SMC or HVC. */
#include <sys/systm.h>
#include <machine/cpufunc.h>
#include <dev/ofw/fdt.h>
#include <dev/ofw/openfirm.h>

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

	if (use_hvc)
		__asm volatile("hvc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3)
		    : "memory");
	else
		__asm volatile("smc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3)
		    : "memory");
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
psci_cpu_on(uint64_t mpidr, paddr_t entry, uint64_t ctx)
{
	return (int)psci_call(PSCI_CPU_ON, mpidr, entry, ctx);
}

/* A board can supply a better reset (QCM2290: PSCI reset just stops). */
void	(*cpu_reset_hook)(void);
void	led_rgb(int, int, int);

void
cpu_reset(void)
{
	led_rgb(1, 1, 1);	/* white: reset requested */
	if (cpu_reset_hook)
		cpu_reset_hook();
	psci_call(PSCI_SYSTEM_RESET, 0, 0, 0);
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
