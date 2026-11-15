/* ARM PL031 real-time clock (QEMU virt): sets the boot-time clock. */
#include <sys/systm.h>
#include <sys/device.h>
#include <machine/cpufunc.h>
#include <machine/pmap.h>
#include <dev/ofw/fdt.h>
#include <dev/ofw/openfirm.h>

#define RTCDR	0x00	/* seconds since the epoch */

void	clock_set_boottime(time_t);

static int
plrtc_attach(struct device *self, struct fdt_attach_args *fa)
{
	struct fdt_reg reg;
	vaddr_t va;
	uint32_t now;

	if (fdt_get_reg(fdt_node(fa->fa_node), 0, &reg))
		return -1;
	va = pmap_mapdev(reg.addr, reg.size);
	now = mmio_read32(va + RTCDR);
	clock_set_boottime(now);
	printf("PL031 RTC, %u s since the epoch\n", now);
	return 0;
}

static const char *const plrtc_compat[] = { "arm,pl031", NULL };
static const struct cfdriver plrtc_cd = {
	"plrtc", plrtc_compat, sizeof(struct device), plrtc_attach, 0, 1,
	CD_ANYSTATUS	/* firmware marks it disabled; reading is harmless */
};
DRIVER(plrtc_cd);
