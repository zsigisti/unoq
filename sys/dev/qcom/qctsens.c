/*
 * Qualcomm temperature sensors ("qcom,tsens-v2").  The firmware sets them
 * up and they measure by themselves; we only read the last result, one
 * register per sensor: tenths of a degree Celsius and a valid bit.
 *
 * Names and limits come from the device tree's thermal zones: "passive"
 * is where Linux starts to slow the chip down, "critical" where it
 * switches the board off.
 */
#include <sys/systm.h>
#include <sys/device.h>
#include <sys/time.h>
#include <sys/queue.h>
#include <sys/sensors.h>
#include <machine/cpufunc.h>
#include <machine/pmap.h>
#include <dev/ofw/fdt.h>
#include <dev/ofw/openfirm.h>
#include <dev/qcom/qcom.h>

/* first register block (TM) */
#define TM_STATUS(n)		(0x00a0 + 4 * (n))
#define  STATUS_TEMP(v)		((int)((v) << 20) >> 20)  /* 12 bits, signed */
#define  STATUS_VALID		(1U << 21)
/* second (SROT) */
#define SROT_HW_VER		0x0000
#define SROT_CTRL		0x0004
#define  CTRL_EN		(1U << 0)
#define  CTRL_SENSOR_EN(v)	(((v) >> 3) & 0xffff)

#define TSENS_MAX		16

static struct {
	vaddr_t		tm;
	int		n;
	uint32_t	cpus;			/* sensors at the CPUs */
	int		warn[TSENS_MAX], crit[TSENS_MAX];	/* 0.1 C */
	struct ksensor	sens[TSENS_MAX];
	struct ksensordev dev;
} ts;

/* One sensor in tenths of a degree; 0 if it has a result. */
static int
tsens_read(int i, int *temp)
{
	uint32_t v = mmio_read32(ts.tm + TM_STATUS(i));

	*temp = STATUS_TEMP(v);
	return v & STATUS_VALID ? 0 : -1;
}

static void
tsens_refresh(struct ksensordev *sd)
{
	struct timeval now;

	microtime(&now);
	for (int i = 0; i < ts.n; i++) {
		struct ksensor *s = &ts.sens[i];
		int t;

		if (tsens_read(i, &t) != 0) {
			s->flags |= SENSOR_FUNKNOWN;
			s->status = SENSOR_S_UNKNOWN;
			continue;
		}
		s->flags &= ~SENSOR_FUNKNOWN;
		s->value = 273150000LL + t * 100000LL;	/* uK */
		s->tv = now;
		s->status = t >= ts.crit[i] ? SENSOR_S_CRIT :
		    t >= ts.warn[i] ? SENSOR_S_WARN : SENSOR_S_OK;
	}
}

/* The hottest CPU sensor, tenths of a degree; -1 if there is none. */
int
qctsens_cpu_temp(void)
{
	int max = -1, t;

	for (int i = 0; i < ts.n; i++)
		if ((ts.cpus & (1U << i)) && tsens_read(i, &t) == 0 && t > max)
			max = t;
	return max;
}

/* What the thermal zones say about our sensors. */
static void
tsens_zones(uint32_t phandle)
{
	int zones = OF_finddevice("/thermal-zones");

	if (zones == -1)
		return;
	for (int z = OF_child(zones); z != 0; z = OF_peer(z)) {
		uint32_t ref[2];
		char name[32];
		size_t l;
		int i;

		if (OF_getpropintarray(z, "thermal-sensors", ref,
		    sizeof(ref)) != sizeof(ref) || ref[0] != phandle ||
		    ref[1] >= (uint32_t)ts.n)
			continue;
		i = ref[1];
		memset(name, 0, sizeof(name));
		OF_getprop(z, "name", name, sizeof(name) - 1);
		l = strlen(name);
		if (l > 8 && strcmp(name + l - 8, "-thermal") == 0)
			name[l - 8] = 0;
		strlcpy(ts.sens[i].desc, name, sizeof(ts.sens[i].desc));
		if (strncmp(name, "cpu", 3) == 0)
			ts.cpus |= 1U << i;
		for (int t = OF_child(OF_getnodebyname(z, "trips")); t != 0;
		    t = OF_peer(t)) {
			int deg = OF_getpropint(t, "temperature", 0) / 100;
			char type[16] = "";

			OF_getprop(t, "type", type, sizeof(type) - 1);
			if (deg == 0)
				continue;
			if (strcmp(type, "critical") == 0)
				ts.crit[i] = deg;
			else if (deg < ts.warn[i])
				ts.warn[i] = deg;
		}
	}
}

static int
qctsens_attach(struct device *self, struct fdt_attach_args *fa)
{
	struct fdt_reg tm, srot;
	uint32_t ctrl, ver;
	vaddr_t sr;

	if (fdt_get_reg(fdt_node(fa->fa_node), 0, &tm) ||
	    fdt_get_reg(fdt_node(fa->fa_node), 1, &srot))
		return -1;
	ts.n = MIN(OF_getpropint(fa->fa_node, "#qcom,sensors", 0), TSENS_MAX);
	sr = pmap_mapdev(srot.addr, srot.size);
	ver = mmio_read32(sr + SROT_HW_VER);
	ctrl = mmio_read32(sr + SROT_CTRL);
	if (ts.n == 0 || !(ctrl & CTRL_EN)) {
		printf("not switched on by the firmware (ctrl %#x)\n", ctrl);
		ts.n = 0;
		return -1;
	}
	ts.tm = pmap_mapdev(tm.addr, tm.size);
	for (int i = 0; i < ts.n; i++) {
		ts.warn[i] = 900;
		ts.crit[i] = 1100;
	}
	tsens_zones(OF_getpropint(fa->fa_node, "phandle", 0));

	strlcpy(ts.dev.xname, self->dv_xname, sizeof(ts.dev.xname));
	ts.dev.refresh = tsens_refresh;
	for (int i = 0; i < ts.n; i++) {
		ts.sens[i].type = SENSOR_TEMP;
		if (!(CTRL_SENSOR_EN(ctrl) & (1U << i)))
			ts.sens[i].flags = SENSOR_FINVALID;
		sensor_attach(&ts.dev, &ts.sens[i]);
	}
	sensordev_install(&ts.dev);
	int t = qctsens_cpu_temp();
	printf("version %u.%u.%u, %d sensors, CPU at %d.%d C\n", ver >> 28,
	    (ver >> 16) & 0xfff, ver & 0xffff, ts.n, t / 10, t % 10);
	return 0;
}

static const char *const qctsens_compat[] = { "qcom,tsens-v2", NULL };
static const struct cfdriver qctsens_cd = {
	"qctsens", qctsens_compat, sizeof(struct device), qctsens_attach, 0, 0, 0
};
DRIVER(qctsens_cd);
