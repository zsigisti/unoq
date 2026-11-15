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
	printf("watchdog, %d s timeout\n", WDT_TIMEOUT);
	return 0;
}

static const char *const qcwdt_compat[] = { "qcom,kpss-wdt", NULL };
static const struct cfdriver qcwdt_cd = {
	"qcwdt", qcwdt_compat, sizeof(struct device), qcwdt_attach, 0, 0, 0
};
DRIVER(qcwdt_cd);
