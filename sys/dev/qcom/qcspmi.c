/*
 * Qualcomm SPMI PMIC arbiter ("qcom,spmi-pmic-arb", v5/v7) and the PMIC
 * real-time clock behind it ("qcom,pm8941-rtc" in the PM4125 on the UNO Q).
 *
 * The arbiter logic follows OpenBSD's sys/dev/fdt/qcspmi.c (ISC licence):
 * reads go through the observer channel of our execution environment,
 * writes through the peripheral's own channel, which only its owner EE
 * may use.  Polled, no interrupts.
 *
 * The PMIC RTC is a seconds counter that runs while the PMIC has power.
 * Linux treats it as read-only on these boards (no "allow-set-time") and
 * keeps the wall-clock offset elsewhere; so do we: rtc_offset is set from
 * userland (/dev/rtc, kept in /var/db/rtc.offset across reboots) and
 * follows every settimeofday().
 */
#include <sys/systm.h>
#include <sys/device.h>
#include <sys/mutex.h>
#include <machine/cpufunc.h>
#include <machine/pmap.h>
#include <dev/ofw/fdt.h>
#include <dev/ofw/openfirm.h>
#include <sys/conf.h>
#include <sys/uio.h>
#include <sys/proc.h>
#include <machine/cpu.h>

#define SPMI_VERSION		0x00
#define  SPMI_VERSION_V5_MIN	0x50000000
#define  SPMI_VERSION_V7_MIN	0x70000000
#define SPMI_COMMAND		0x00
#define  OP_EXT_WRITEL		(0u << 27)
#define  OP_EXT_READL		(1u << 27)
#define  CMD_ADDR(x)		(((x) & 0xff) << 4)
#define  CMD_LEN(x)		(((x) & 0x7) << 0)
#define SPMI_STATUS		0x08
#define  STATUS_DONE		(1 << 0)
#define  STATUS_FAILURE		(1 << 1)
#define  STATUS_DENIED		(1 << 2)
#define  STATUS_DROPPED		(1 << 3)
#define SPMI_WDATA0		0x10
#define SPMI_WDATA1		0x14
#define SPMI_RDATA0		0x18
#define SPMI_RDATA1		0x1c

#define MAX_PPID		4096
#define PPID_VALID		(1u << 15)

enum { R_CORE, R_CHNLS, R_OBSRVR, R_INTR, R_CNFG, R_MAX };
static const char *const regnames[R_MAX] = {
	"core", "chnls", "obsrvr", "intr", "cnfg"
};

static struct {
	vaddr_t		va[R_MAX];
	int		ee;
	int		max_periph;
	uint32_t	chan_stride, obsv_ee_stride, obsv_apid_stride;
	uint32_t	apid_map, owner_table;
	uint16_t	ppid_to_apid[MAX_PPID];
	uint8_t		write_ee[1024];
	int		ok;
} sp;

static inline uint32_t rd(int r, uint32_t off) { return mmio_read32(sp.va[r] + off); }
static inline void wr(int r, uint32_t off, uint32_t v) { mmio_write32(sp.va[r] + off, v); }

static int
apid_of(uint8_t sid, uint16_t addr, uint16_t *apid)
{
	uint16_t ppid = (sid << 8) | (addr >> 8);

	/* ppid is 12 bits; a sid above 15 (or a bad reg) must not index
	 * past ppid_to_apid */
	if (!sp.ok || sid > 15 || ppid >= MAX_PPID ||
	    !(sp.ppid_to_apid[ppid] & PPID_VALID))
		return ENXIO;
	*apid = sp.ppid_to_apid[ppid] & 0x7fff;
	return 0;
}

static int
wait_done(int r, uint32_t statoff)
{
	for (int i = 0; i < 10000; i++) {
		uint32_t s = rd(r, statoff);
		if (s & (STATUS_FAILURE | STATUS_DENIED | STATUS_DROPPED))
			return EIO;
		if (s & STATUS_DONE)
			return 0;
		delay(1);
	}
	return ETIMEDOUT;
}

/* one transfer at a time: command, status poll and data registers */
static struct mutex spmi_mtx = MUTEX_INITIALIZER(IPL_HIGH);

/* Extended register read, 1..8 bytes, from PMIC slave sid. */
int
spmi_read(uint8_t sid, uint16_t addr, void *buf, size_t len)
{
	uint8_t *b = buf;
	uint16_t apid;
	uint32_t base, v;
	int err;

	if (len == 0 || len > 8)
		return EINVAL;
	if ((err = apid_of(sid, addr, &apid)) != 0)
		return err;
	base = sp.obsv_ee_stride * sp.ee + sp.obsv_apid_stride * apid;
	mtx_enter(&spmi_mtx);
	wr(R_OBSRVR, base + SPMI_COMMAND,
	    OP_EXT_READL | CMD_ADDR(addr) | CMD_LEN(len - 1));
	if ((err = wait_done(R_OBSRVR, base + SPMI_STATUS)) == 0) {
		v = rd(R_OBSRVR, base + SPMI_RDATA0);
		memcpy(b, &v, MIN(len, 4));
		if (len > 4) {
			v = rd(R_OBSRVR, base + SPMI_RDATA1);
			memcpy(b + 4, &v, len - 4);
		}
	}
	mtx_leave(&spmi_mtx);
	return err;
}

/* Extended register write, 1..8 bytes; only peripherals we own. */
int
spmi_write(uint8_t sid, uint16_t addr, const void *buf, size_t len)
{
	const uint8_t *b = buf;
	uint16_t apid;
	uint32_t base, v = 0;
	int err;

	if (len == 0 || len > 8)
		return EINVAL;
	if ((err = apid_of(sid, addr, &apid)) != 0)
		return err;
	if (sp.write_ee[apid] != sp.ee)
		return EPERM;
	base = sp.chan_stride * apid;
	mtx_enter(&spmi_mtx);
	memcpy(&v, b, MIN(len, 4));
	wr(R_CHNLS, base + SPMI_WDATA0, v);
	if (len > 4) {
		v = 0;
		memcpy(&v, b + 4, len - 4);
		wr(R_CHNLS, base + SPMI_WDATA1, v);
	}
	wr(R_CHNLS, base + SPMI_COMMAND,
	    OP_EXT_WRITEL | CMD_ADDR(addr) | CMD_LEN(len - 1));
	err = wait_done(R_CHNLS, base + SPMI_STATUS);
	mtx_leave(&spmi_mtx);
	return err;
}

/* ---------------- PMIC RTC ---------------- */

#define RTC_CTRL	0x46	/* bit 7: RTC enabled */
#define RTC_READ	0x48	/* 32-bit seconds, little endian */

static int	rtc_sid = -1;
static uint16_t	rtc_base;
int64_t		rtc_offset;	/* wall clock - counter, seconds */
int		rtc_offset_valid;

void	clock_set_boottime(time_t);

/* The counter, read so that a carry between the bytes can't tear it. */
int
qcrtc_counter(uint32_t *secs)
{
	uint8_t a[4], b;
	int err;

	if (rtc_sid < 0)
		return ENXIO;
	for (int tries = 0; tries < 3; tries++) {
		if ((err = spmi_read(rtc_sid, rtc_base + RTC_READ, a, 4)) ||
		    (err = spmi_read(rtc_sid, rtc_base + RTC_READ, &b, 1)))
			return err;
		if (b == a[0]) {	/* low byte unchanged: no carry */
			*secs = a[0] | a[1] << 8 | a[2] << 16 |
			    (uint32_t)a[3] << 24;
			return 0;
		}
	}
	return EIO;
}

/* wall clock = counter + offset; settimeofday() moves the offset */
static void
qcrtc_clock_set(time_t now)
{
	uint32_t c;

	if (qcrtc_counter(&c) == 0) {
		rtc_offset = (int64_t)now - c;
		rtc_offset_valid = 1;
	}
}

/*
 * /dev/rtc: reading gives the offset ("" until the clock was set), and
 * writing an offset sets the clock from the counter.  /etc/rc writes the
 * saved offset at boot, "rc shutdown" saves it.
 */
static int
rtc_read(dev_t dev, struct uio *uio, int ioflag)
{
	char buf[32];
	int n;

	if (!rtc_offset_valid || uio->uio_offset > 0)
		return 0;
	/* the clock may have been slewed since it was set */
	qcrtc_clock_set(nsecrealtime() /
	    1000000000LL);
	n = snprintf(buf, sizeof(buf), "%lld\n", (long long)rtc_offset);
	return uiomove(buf, MIN((size_t)n, uio->uio_resid), uio);
}

static int
rtc_write(dev_t dev, struct uio *uio, int ioflag)
{
	char buf[32];
	size_t n = MIN(uio->uio_resid, sizeof(buf) - 1);
	uint32_t c;
	int err;

	if ((err = suser(curproc)) != 0)
		return err;
	if ((err = uiomove(buf, n, uio)) != 0)
		return err;
	buf[n] = 0;
	int64_t off = strtol(buf, NULL, 10);
	if ((err = qcrtc_counter(&c)) != 0)
		return err;
	rtc_offset = off;
	rtc_offset_valid = 1;
	clock_set_boottime((time_t)(c + off));
	return 0;
}

static int rtc_open(dev_t d, int f, struct proc *p) { return 0; }
static int rtc_close(dev_t d, int f, struct proc *p) { return 0; }

static const struct cdevsw rtc_cdevsw = {
	"rtc", rtc_open, rtc_close, rtc_read, rtc_write, NULL, NULL, NULL, NULL
};

static void
qcrtc_probe(void)
{
	int node = fdt_find_compatible("qcom,pm8941-rtc");
	uint32_t reg[2], base, secs;
	uint8_t ctrl;

	if (node <= 0) {
		printf("qcrtc: no qcom,pm8941-rtc node\n");
		return;
	}
	/*
	 * The PMIC parent's reg is <usid SPMI_USID>; ours is
	 * <rtc-base>, <alarm-base>: only the first cell matters.
	 */
	if (OF_getpropintarray(OF_parent(node), "reg", reg, sizeof(reg)) <
	    (int)sizeof(uint32_t) ||
	    OF_getpropintarray(node, "reg", &base, sizeof(base)) <
	    (int)sizeof(base)) {
		printf("qcrtc: unexpected reg properties\n");
		return;
	}
	rtc_sid = reg[0];
	rtc_base = base;
	if (spmi_read(rtc_sid, rtc_base + RTC_CTRL, &ctrl, 1) != 0 ||
	    qcrtc_counter(&secs) != 0) {
		printf("qcrtc: PMIC RTC at sid %d 0x%x not readable\n",
		    rtc_sid, rtc_base);
		rtc_sid = -1;
		return;
	}
	printf("qcrtc: PMIC RTC sid %d 0x%x, %s, counter %u s\n", rtc_sid,
	    rtc_base, (ctrl & 0x80) ? "running" : "STOPPED", secs);
	{
		extern void (*clock_set_hook)(time_t);
		clock_set_hook = qcrtc_clock_set;
	}
	cdev_register(CDEV_RTC, &rtc_cdevsw);
}

static int
regindex(int node, const char *name)
{
	char names[128];
	int len = OF_getprop(node, "reg-names", names, sizeof(names));

	if (len > (int)sizeof(names))
		len = sizeof(names);
	names[sizeof(names) - 1] = 0;
	for (int i = 0, off = 0; off < len; i++) {
		if (strcmp(names + off, name) == 0)
			return i;
		off += strlen(names + off) + 1;
	}
	return -1;
}

static int
qcspmi_attach(struct device *self, struct fdt_attach_args *fa)
{
	int node = fa->fa_node;
	struct fdt_reg reg;
	uint32_t ver;

	for (int r = 0; r < R_MAX; r++) {
		int i = regindex(node, regnames[r]);
		if (i < 0 || fdt_get_reg(fdt_node(node), i, &reg)) {
			printf("no %s registers\n", regnames[r]);
			return -1;
		}
		sp.va[r] = pmap_mapdev(reg.addr, reg.size);
	}
	ver = rd(R_CORE, SPMI_VERSION);
	if (ver < SPMI_VERSION_V5_MIN) {
		printf("arbiter version %#x unsupported\n", ver);
		return -1;
	}
	if (ver < SPMI_VERSION_V7_MIN) {
		sp.max_periph = 512;
		sp.chan_stride = 0x10000;
		sp.obsv_ee_stride = 0x10000;
		sp.obsv_apid_stride = 0x80;
		sp.apid_map = 0x900;
		sp.owner_table = 0x700;
	} else {
		sp.max_periph = 1024;
		sp.chan_stride = 0x1000;
		sp.obsv_ee_stride = 0x8000;
		sp.obsv_apid_stride = 0x20;
		sp.apid_map = 0x2000;
		sp.owner_table = 0;
	}
	sp.ee = OF_getpropint(node, "qcom,ee", 0);

	/* ppid -> apid, preferring the channel our EE may write */
	int n = 0;
	for (int i = 0; i < sp.max_periph; i++) {
		uint32_t v = rd(R_CORE, sp.apid_map + i * 4);
		if (v == 0)
			continue;
		uint16_t ppid = (v >> 8) & 0xfff;
		sp.write_ee[i] = rd(R_CNFG, sp.owner_table + i * 4) & 0x7;
		if (!(sp.ppid_to_apid[ppid] & PPID_VALID) ||
		    sp.write_ee[i] == sp.ee)
			sp.ppid_to_apid[ppid] = PPID_VALID | i;
		n++;
	}
	sp.ok = 1;
	printf("PMIC arbiter v%d (%#x), ee %d, %d peripherals\n", ver >> 28,
	    ver, sp.ee, n);
	qcrtc_probe();
	return 0;
}

static const char *const qcspmi_compat[] = { "qcom,spmi-pmic-arb", NULL };
static const struct cfdriver qcspmi_cd = {
	"qcspmi", qcspmi_compat, sizeof(struct device), qcspmi_attach, 0, 1, 0
};
DRIVER(qcspmi_cd);
