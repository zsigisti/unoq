/*
 * Qualcomm APSS watchdog (qcom,kpss-wdt layout, 32768 Hz sleep clock).
 * Armed at attach with a 30 s bite and petted from the clock tick, so a
 * hung test kernel resets the board instead of stranding it.
 */
#include <sys/systm.h>
#include <sys/device.h>
#include <machine/cpufunc.h>
#include <machine/pmap.h>
#include <dev/ofw/fdt.h>
#include <dev/ofw/openfirm.h>

#define WDT_RST		0x04
#define WDT_EN		0x08
#define WDT_BARK_TIME	0x10
#define WDT_BITE_TIME	0x14
#define WDT_RATE	32768
#define WDT_TIMEOUT	30

static vaddr_t wdt;

/*
 * Reset by letting the watchdog bite.  On the UNO Q this lands in the
 * firmware's crash-dump mode, from which tools/sahara-dump.py reads our
 * log and resets the board into Debian; PSCI SYSTEM_RESET just stops.
 */
static void
qcwdt_reset(void)
{
	mmio_write32(wdt + WDT_EN, 0);
	mmio_write32(wdt + WDT_BITE_TIME, 1);
	mmio_write32(wdt + WDT_RST, 1);
	mmio_write32(wdt + WDT_EN, 1);
	delay(2000000);
	printf("qcwdt: no bite after 2 s (writes ignored?), trying PSCI\n");
}

/* Safety net for PSCI SYSTEM_RESET: bite in secs unless reset first. */
static void
qcwdt_arm(int secs)
{
	mmio_write32(wdt + WDT_EN, 0);
	mmio_write32(wdt + WDT_RST, 1);
	mmio_write32(wdt + WDT_BITE_TIME, secs * WDT_RATE);
	mmio_write32(wdt + WDT_EN, 1);
}

void
qcwdt_pet(void)
{
	if (wdt)
		mmio_write32(wdt + WDT_RST, 1);
}

static int
qcwdt_attach(struct device *self, struct fdt_attach_args *fa)
{
	struct fdt_reg reg;

	if (cmdline_get("nowdog")) {
		printf("disabled by nowdog\n");
		return -1;
	}
	if (fdt_get_reg(fdt_node(fa->fa_node), 0, &reg))
		return -1;
	wdt = pmap_mapdev(reg.addr, reg.size);
	mmio_write32(wdt + WDT_EN, 0);
	mmio_write32(wdt + WDT_RST, 1);
	mmio_write32(wdt + WDT_BARK_TIME, 0x7fffffff);	/* no bark irq */
	mmio_write32(wdt + WDT_BITE_TIME, WDT_TIMEOUT * WDT_RATE);
	mmio_write32(wdt + WDT_EN, 1);
	{
		extern void (*cpu_reset_hook)(void);
		extern void (*cpu_reset_arm)(int);
		cpu_reset_hook = qcwdt_reset;
		cpu_reset_arm = qcwdt_arm;
	}
	printf("watchdog, %d s timeout (also used for reset)\n", WDT_TIMEOUT);
	return 0;
}

static const char *const qcwdt_compat[] = { "qcom,kpss-wdt", NULL };
static const struct cfdriver qcwdt_cd = {
	"qcwdt", qcwdt_compat, sizeof(struct device), qcwdt_attach, 0, 0, 0
};
DRIVER(qcwdt_cd);
