/*
 * CPU clock ("qcom,cpufreq-hw").  The firmware leaves a table of speeds in
 * the block, each with its voltage, and the hardware does the switching:
 * we write the number of a step, it moves the clock and the voltage for all
 * four cores.  Register layout as in Linux's qcom-cpufreq-hw.c.
 *
 * The board comes up on a middle step.  We take the highest one that is not
 * marked as a boost, look at the CPU temperature once a second, and go down
 * a step at a time while it is at HOT or above, up again below COOL.
 *
 * sysctl hw.cpuspeed is the speed in MHz, hw.setperf the wanted step from 0
 * to 100 (root).  Boot option cpufreq=probe only reports, cpufreq=keep also
 * leaves the firmware's step but lets hw.setperf change it.
 */
#include <sys/systm.h>
#include <sys/device.h>
#include <sys/lock.h>
#include <sys/timeout.h>
#include <machine/cpufunc.h>
#include <machine/bootinfo.h>
#include <machine/pmap.h>
#include <dev/ofw/fdt.h>
#include <dev/qcom/qcom.h>

#define REG_ENABLE		0x000
#define REG_DCVS_CTRL		0x0bc
#define  DCVS_PER_CORE		(1U << 0)
#define REG_FREQ_LUT(i)		(0x110 + 32 * (i))
#define  LUT_SRC(v)		((v) >> 30)
#define  LUT_LVAL(v)		((v) & 0xff)
#define  LUT_CORES(v)		(((v) >> 16) & 7)
#define  LUT_BOOST		1		/* LUT_CORES: for one core */
#define REG_VOLT_LUT(i)		(0x114 + 32 * (i))
#define  LUT_MV(v)		((v) & 0xfff)
#define REG_LIMIT		0x704		/* most it allows now */
#define  LIMIT_LVAL(v)		((v) & 0x3ff)
#define REG_PERF_STATE		0x920
#define LUT_MAX			40

#define XO_KHZ			19200
#define ALT_KHZ			300000		/* GPLL0 / 2 */

#define HOT			900		/* 0.1 C, the zones' passive trip */
#define COOL			850

static struct {
	vaddr_t		va;
	int		n;			/* steps */
	int		percore;
	int		want;			/* step asked for */
	int		cur;			/* step set: lower when hot */
	uint8_t		idx[LUT_MAX];		/* step -> row of the table */
	uint32_t	khz[LUT_MAX];
	struct spinlock	lock;			/* want, cur, REG_PERF_STATE */
	struct timeout	to;
} cf;

static void
cf_set(int step)
{
	cf.cur = step;
	mmio_write32(cf.va + REG_PERF_STATE, cf.idx[step]);
	if (cf.percore)
		for (int i = 1; i < 4; i++)
			mmio_write32(cf.va + REG_PERF_STATE + 4 * i,
			    cf.idx[step]);
}

/*
 * The speed now: our step, or less when the hardware holds it back (it has
 * a limiter of its own, against heat and current).
 */
static uint32_t
cf_khz(void)
{
	uint32_t lim = LIMIT_LVAL(mmio_read32(cf.va + REG_LIMIT)) * XO_KHZ;
	uint32_t khz = cf.khz[cf.cur];

	return lim != 0 && lim < khz ? lim : khz;
}

static void
cf_tick(void *arg)
{
	int t = qctsens_cpu_temp(), was, now;

	spin_lock(&cf.lock);
	was = cf.cur;
	if (t >= HOT && cf.cur > 0)
		cf_set(cf.cur - 1);
	else if (t < COOL && cf.cur < cf.want)
		cf_set(cf.cur + 1);
	now = cf.cur;
	spin_unlock(&cf.lock);
	if (now < was)
		printf("qccpufreq0: %d.%d C, down to %u MHz\n", t / 10, t % 10,
		    cf.khz[now] / 1000);
	timeout_add_sec(&cf.to, 1);
}

/* hw.cpuspeed; 0 when we don't know */
int
qccpufreq_mhz(void)
{
	return cf.n ? cf_khz() / 1000 : 0;
}

/* hw.setperf: 0..100, -1 when there is nothing to set */
int
qccpufreq_getperf(void)
{
	return cf.n > 1 ? cf.want * 100 / (cf.n - 1) : -1;
}

int
qccpufreq_setperf(int perf)
{
	if (cf.n < 2)
		return EOPNOTSUPP;
	if (perf < 0 || perf > 100)
		return EINVAL;
	spin_lock(&cf.lock);
	cf.want = (perf * (cf.n - 1) + 50) / 100;
	cf_set(cf.want);
	spin_unlock(&cf.lock);
	return 0;
}

static int
qccpufreq_attach(struct device *self, struct fdt_attach_args *fa)
{
	const char *opt = cmdline_get("cpufreq");
	uint32_t prev = 0, khz, v, row;
	struct fdt_reg reg;

	if (fdt_get_reg(fdt_node(fa->fa_node), 0, &reg))
		return -1;
	cf.va = pmap_mapdev(reg.addr, reg.size);
	if (!(mmio_read32(cf.va + REG_ENABLE) & 1)) {
		printf("not switched on by the firmware\n");
		return -1;
	}
	cf.percore = mmio_read32(cf.va + REG_DCVS_CTRL) & DCVS_PER_CORE;
	row = mmio_read32(cf.va + REG_PERF_STATE);
	printf("steps");
	/* the same speed twice ends the table */
	for (int i = 0; i < LUT_MAX; i++, prev = khz) {
		v = mmio_read32(cf.va + REG_FREQ_LUT(i));
		khz = LUT_SRC(v) ? LUT_LVAL(v) * XO_KHZ : ALT_KHZ;
		if (i > 0 && khz == prev)
			break;
		printf(" %u%s/%umV", khz / 1000,
		    LUT_CORES(v) == LUT_BOOST ? "(boost)" : "",
		    LUT_MV(mmio_read32(cf.va + REG_VOLT_LUT(i))));
		if (LUT_CORES(v) == LUT_BOOST)
			continue;
		if (i <= (int)row)
			cf.cur = cf.want = cf.n;	/* the firmware's */
		cf.idx[cf.n] = i;
		cf.khz[cf.n++] = khz;
	}
	if (cf.n == 0) {
		printf(": none\n");
		return -1;
	}
	printf("; was at %u MHz%s\n", cf_khz() / 1000,
	    cf.percore ? ", per core" : "");
	if (opt != NULL && strcmp(opt, "probe") == 0) {
		cf.n = 0;
		return 0;
	}
	if (opt == NULL || strcmp(opt, "keep") != 0) {
		cf.want = cf.n - 1;
		cf_set(cf.want);
	}
	timeout_set(&cf.to, cf_tick, NULL);
	timeout_add_sec(&cf.to, 1);
	return 0;
}

static const char *const qccpufreq_compat[] = { "qcom,cpufreq-hw", NULL };
static const struct cfdriver qccpufreq_cd = {
	"qccpufreq", qccpufreq_compat, sizeof(struct device), qccpufreq_attach,
	0, 0, CD_DEFER	/* timeouts, and after qctsens */
};
DRIVER(qccpufreq_cd);
