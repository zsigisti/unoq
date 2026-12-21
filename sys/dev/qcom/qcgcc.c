/*
 * Qualcomm QCM2290 global clock controller: just enough to power the
 * primary USB controller (offsets from Linux gcc-qcm2290.c).  Clock
 * sources are left as firmware set them except the two USB RCGs.
 */
#include <sys/systm.h>
#include <sys/mutex.h>
#include <machine/cpufunc.h>
#include <machine/pmap.h>
#include <dev/ofw/fdt.h>
#include <dev/ofw/openfirm.h>
#include <dev/qcom/qcom.h>

#define GCC_USB30_PRIM_BCR		0x1a000
#define GCC_USB30_PRIM_GDSCR		0x1a004
#define GCC_USB30_PRIM_MASTER_CBCR	0x1a010
#define GCC_USB30_PRIM_SLEEP_CBCR	0x1a014
#define GCC_USB30_PRIM_MOCK_UTMI_CBCR	0x1a018
#define GCC_USB30_PRIM_MASTER_RCGR	0x1a01c
#define GCC_USB30_PRIM_MOCK_UTMI_RCGR	0x1a034
#define GCC_USB3_PRIM_PHY_COM_AUX_CBCR	0x1a054
#define GCC_USB3_PRIM_PHY_PIPE_CBCR	0x1a058
#define GCC_USB3_PRIM_PHY_AUX_RCGR	0x1a060
#define GCC_USB3_PHY_PRIM_SP0_BCR	0x1b000
#define GCC_USB3PHY_PHY_PRIM_SP0_BCR	0x1b008
#define GCC_SYS_NOC_USB3_PRIM_AXI_CBCR	0x1a080
#define GCC_CFG_NOC_USB3_PRIM_AXI_CBCR	0x1a084
#define GCC_QUSB2PHY_PRIM_BCR		0x1c000
#define GCC_AHB2PHY_USB_CBCR		0x1d008
#define GCC_USB3_PRIM_CLKREF_CBCR	0x9f000

#define CBCR_ENABLE	(1U << 0)
#define CBCR_OFF	(1U << 31)
#define GDSC_SW_COLLAPSE (1U << 0)
#define GDSC_PWR_ON	(1U << 31)
#define RCG_CMD_UPDATE	(1U << 0)
#define RCG_CMD_ROOT_EN	(1U << 1)

static vaddr_t gcc;

static int
wait_clear(vaddr_t reg, uint32_t bit, const char *what)
{
	for (int i = 0; i < 2000; i++) {
		if (!(mmio_read32(reg) & bit))
			return 0;
		delay(10);
	}
	printf("qcgcc: %s timeout (reg %#x)\n", what, mmio_read32(reg));
	return -1;
}

static void
branch_on(uint32_t off, const char *name)
{
	mmio_write32(gcc + off, mmio_read32(gcc + off) | CBCR_ENABLE);
	if (wait_clear(gcc + off, CBCR_OFF, "branch"))
		printf("qcgcc: %s stays off (non-fatal if unused)\n", name);
}

/* RCG2: src select [10:8], divider [4:0] = 2*div-1 (half-integer). */
static void
rcg_set(uint32_t rcgr, int src, int div2)
{
	uint32_t cfg = mmio_read32(gcc + rcgr + 4);

	cfg &= ~((7U << 8) | 0x1fU | (3U << 12));	/* src, div, mode */
	cfg |= ((uint32_t)src << 8) | (uint32_t)(div2 - 1);
	mmio_write32(gcc + rcgr + 4, cfg);
	mmio_write32(gcc + rcgr, mmio_read32(gcc + rcgr) | RCG_CMD_UPDATE);
	wait_clear(gcc + rcgr, RCG_CMD_UPDATE, "rcg update");
}

static void
bcr_pulse(uint32_t off)
{
	mmio_write32(gcc + off, 1);
	delay(100);
	mmio_write32(gcc + off, 0);
	delay(100);
}

int
qcgcc_usb_enable(void)
{
	int node = fdt_find_compatible("qcom,gcc-qcm2290");
	struct fdt_reg reg;

	if (node <= 0 || fdt_get_reg(fdt_node(node), 0, &reg))
		return -1;
	if (gcc == 0)
		gcc = pmap_mapdev(reg.addr, reg.size);

	/* power domain */
	mmio_write32(gcc + GCC_USB30_PRIM_GDSCR,
	    mmio_read32(gcc + GCC_USB30_PRIM_GDSCR) & ~GDSC_SW_COLLAPSE);
	for (int i = 0; i < 1000 &&
	    !(mmio_read32(gcc + GCC_USB30_PRIM_GDSCR) & GDSC_PWR_ON); i++)
		delay(10);
	if (!(mmio_read32(gcc + GCC_USB30_PRIM_GDSCR) & GDSC_PWR_ON))
		printf("qcgcc: usb30 gdsc did not power on\n");

	/* master 133.33 MHz = GPLL0_OUT_EARLY (src 1) / 4.5; utmi = TCXO */
	rcg_set(GCC_USB30_PRIM_MASTER_RCGR, 1, 9);
	rcg_set(GCC_USB30_PRIM_MOCK_UTMI_RCGR, 0, 1);

	branch_on(GCC_CFG_NOC_USB3_PRIM_AXI_CBCR, "cfg_noc_usb3_prim_axi_cbcr");
	branch_on(GCC_SYS_NOC_USB3_PRIM_AXI_CBCR, "sys_noc_usb3_prim_axi_cbcr");
	branch_on(GCC_USB30_PRIM_MASTER_CBCR, "usb30_prim_master_cbcr");
	branch_on(GCC_USB30_PRIM_SLEEP_CBCR, "usb30_prim_sleep_cbcr");
	branch_on(GCC_USB30_PRIM_MOCK_UTMI_CBCR, "usb30_prim_mock_utmi_cbcr");
	branch_on(GCC_AHB2PHY_USB_CBCR, "ahb2phy_usb_cbcr");
	branch_on(GCC_USB3_PRIM_PHY_COM_AUX_CBCR, "usb3_prim_phy_com_aux_cbcr");
	branch_on(GCC_USB3_PRIM_CLKREF_CBCR, "usb3_prim_clkref_cbcr");

	/* controller reset */
	bcr_pulse(GCC_USB30_PRIM_BCR);
	return 0;
}

/* QMP USB3 PHY: both of its block resets ("phy", "phy_phy") */
void
qcgcc_usb3phy_reset(int assert)
{
	if (gcc == 0)
		return;
	mmio_write32(gcc + GCC_USB3PHY_PHY_PRIM_SP0_BCR, assert ? 1 : 0);
	mmio_write32(gcc + GCC_USB3_PHY_PRIM_SP0_BCR, assert ? 1 : 0);
}

/* cfg_ahb, ref and com_aux (aux source = TCXO 19.2 MHz) */
int
qcgcc_usb3phy_clocks(void)
{
	if (gcc == 0)
		return -1;
	rcg_set(GCC_USB3_PRIM_PHY_AUX_RCGR, 0, 1);
	branch_on(GCC_AHB2PHY_USB_CBCR, "ahb2phy_usb_cbcr");
	branch_on(GCC_USB3_PRIM_CLKREF_CBCR, "usb3_prim_clkref_cbcr");
	branch_on(GCC_USB3_PRIM_PHY_COM_AUX_CBCR, "usb3_prim_phy_com_aux_cbcr");
	return 0;
}

/*
 * The pipe clock comes from the PHY itself, so its branch has no halt
 * status worth waiting for (Linux: BRANCH_HALT_SKIP).
 */
void
qcgcc_usb3phy_pipe(int on)
{
	uint32_t v;

	if (gcc == 0)
		return;
	v = mmio_read32(gcc + GCC_USB3_PRIM_PHY_PIPE_CBCR);
	v = on ? v | CBCR_ENABLE : v & ~CBCR_ENABLE;
	mmio_write32(gcc + GCC_USB3_PRIM_PHY_PIPE_CBCR, v);
}

void
qcgcc_qusb2_reset(int assert)
{
	if (gcc)
		mmio_write32(gcc + GCC_QUSB2PHY_PRIM_BCR, assert ? 1 : 0);
}

/*
 * QUPv3 wrapper 0 serial engines (s0..s5): the wrapper's AHB/core
 * clocks and one SE clock, set to the table rate that gives an exact
 * divider for `want` Hz.  Offsets and the M/N table from Linux
 * gcc-qcm2290.c; GPLL0_OUT_AUX2 (RCG source 2) runs at 300 MHz.
 */
#define GCC_APCS_CLOCK_BRANCH_ENA_VOTE_1	0x7900c
static const struct {
	uint32_t	rcgr, cbcr, vote;
} qup_se[6] = {
	{ 0x1f148, 0x1f144, 10 }, { 0x1f278, 0x1f274, 11 },
	{ 0x1f3a8, 0x1f3a4, 12 }, { 0x1f4d8, 0x1f4d4, 13 },
	{ 0x1f608, 0x1f604, 14 }, { 0x1f738, 0x1f734, 15 },
};
static const struct {
	uint32_t	hz;
	uint8_t		src, prediv;	/* prediv = 2 * divider - 1 */
	uint16_t	m, n;
} qup_ftbl[] = {
	{ 7372800, 2, 1, 384, 15625 },	{ 14745600, 2, 1, 768, 15625 },
	{ 19200000, 0, 1, 0, 0 },	{ 29491200, 2, 1, 1536, 15625 },
	{ 32000000, 2, 1, 8, 75 },	{ 48000000, 2, 1, 4, 25 },
	{ 64000000, 2, 1, 16, 75 },	{ 75000000, 2, 7, 0, 0 },
	{ 80000000, 2, 1, 4, 15 },	{ 96000000, 2, 1, 8, 25 },
	{ 100000000, 2, 5, 0, 0 },	{ 102400000, 2, 1, 128, 375 },
	{ 112000000, 2, 1, 28, 75 },	{ 117964800, 2, 1, 6144, 15625 },
	{ 120000000, 2, 4, 0, 0 },
};

static int
gcc_map(void)
{
	int node = fdt_find_compatible("qcom,gcc-qcm2290");
	struct fdt_reg reg;

	if (gcc)
		return 0;
	if (node <= 0 || fdt_get_reg(fdt_node(node), 0, &reg))
		return -1;
	gcc = pmap_mapdev(reg.addr, reg.size);
	return 0;
}

/*
 * The QUP serial engines (UARTs, i2c) share the branch vote register, and
 * a UART reprograms its clock on a termios change: one at a time.
 */
static struct mutex qup_mtx = MUTEX_INITIALIZER(IPL_HIGH);

/* Returns the SE clock rate chosen (a multiple of want if possible), 0 on error. */
uint32_t
qcgcc_qup_enable(int se, uint32_t want)
{
	uint32_t vote, cfg, best = 0, hz = 0;
	int bi = -1;

	if (se < 0 || se >= 6 || gcc_map())
		return 0;
	/* smallest table rate that is an exact multiple, else the closest */
	for (int i = 0; i < (int)nitems(qup_ftbl); i++)
		if (qup_ftbl[i].hz >= want && qup_ftbl[i].hz % want == 0) {
			bi = i;
			break;
		}
	if (bi < 0)
		for (int i = 0; i < (int)nitems(qup_ftbl); i++) {
			uint32_t d = (qup_ftbl[i].hz + want - 1) / want;
			uint32_t err = qup_ftbl[i].hz / d > want ?
			    qup_ftbl[i].hz / d - want : want - qup_ftbl[i].hz / d;
			if (bi < 0 || err < best) {
				bi = i;
				best = err;
			}
		}

	/* wrapper m/s AHB (6, 7), core (8), core_2x (9) and the SE clock */
	mtx_enter(&qup_mtx);
	vote = mmio_read32(gcc + GCC_APCS_CLOCK_BRANCH_ENA_VOTE_1);
	vote |= (0xfU << 6) | (1U << qup_se[se].vote);
	mmio_write32(gcc + GCC_APCS_CLOCK_BRANCH_ENA_VOTE_1, vote);

	uint32_t r = qup_se[se].rcgr;
	uint16_t m = qup_ftbl[bi].m, n = qup_ftbl[bi].n;
	if (n) {
		mmio_write32(gcc + r + 8, m);
		mmio_write32(gcc + r + 0xc, ~(uint32_t)(n - m) & 0xffff);
		mmio_write32(gcc + r + 0x10, ~(uint32_t)n & 0xffff);
	}
	cfg = mmio_read32(gcc + r + 4);
	cfg &= ~((7U << 8) | 0x1fU | (3U << 12));
	cfg |= ((uint32_t)qup_ftbl[bi].src << 8) | qup_ftbl[bi].prediv;
	if (n && m != n)
		cfg |= 2U << 12;		/* dual-edge M/N mode */
	mmio_write32(gcc + r + 4, cfg);
	mmio_write32(gcc + r, mmio_read32(gcc + r) | RCG_CMD_UPDATE);
	if (!wait_clear(gcc + r, RCG_CMD_UPDATE, "qup rcg update") &&
	    !wait_clear(gcc + qup_se[se].cbcr, CBCR_OFF, "qup se clock"))
		hz = qup_ftbl[bi].hz;
	mtx_leave(&qup_mtx);
	return hz;
}

/*
 * SDCC applications clock: on sdhci-msm the SDHCI clock divider is
 * unused, the SDCLK comes straight from this RCG (for DDR bus modes
 * the core runs at twice the card clock).  RCG2 tables from Linux
 * gcc-qcm2290.c: rate = parent * 2/(hid+1) * m/n with hid = 2*prediv-1
 * and src a parent-map index.  Only the freq_tbl rates are reachable.
 */
#define GCC_SDCC1_APPS_RCGR	0x38028
#define GCC_SDCC2_APPS_RCGR	0x1e00c
#define SDCC_MND_MASK		0xff	/* mnd_width = 8 */

struct sdcc_ftbl {
	uint32_t	hz, src;
	uint16_t	hid, m, n;
};
/* src index -> parent rate in Hz (0 = not used / unknown) */
static const uint32_t sdcc1_parents[] = {
	19200000, 0, 300000000, 0, 384000000, 0, 0, 0
};
static const uint32_t sdcc2_parents[] = {
	19200000, 0, 300000000, 808000000, 0, 0, 0, 0
};
static const struct sdcc_ftbl sdcc1_ftbl[] = {
	{ 144000,    0, 31,  3, 25 },	/* TCXO 19.2 MHz */
	{ 400000,    0, 23,  1,  4 },
	{ 20000000,  2,  9,  1,  3 },	/* GPLL0 AUX2 300 MHz */
	{ 25000000,  2, 11,  1,  2 },
	{ 50000000,  2, 11,  0,  0 },
	{ 100000000, 2,  5,  0,  0 },
	{ 192000000, 4,  3,  0,  0 },	/* GPLL6 384 MHz */
	{ 384000000, 4,  1,  0,  0 },
};
static const struct sdcc_ftbl sdcc2_ftbl[] = {
	{ 400000,    0, 23,  1,  4 },	/* TCXO 19.2 MHz */
	{ 19200000,  0,  1,  0,  0 },
	{ 25000000,  2, 23,  0,  0 },	/* GPLL0 AUX2 300 MHz */
	{ 50000000,  2, 11,  0,  0 },
	{ 100000000, 2,  5,  0,  0 },
	{ 202000000, 3,  7,  0,  0 },	/* GPLL7 808 MHz */
};

static uint32_t sdcc_saved[2][8];	/* rcgr..rcgr+0x1c per sdcc */
static int sdcc_saved_ok[2];

static int
sdcc_setup(int sdcc, uint32_t *rcgr, const struct sdcc_ftbl **tbl,
    int *ntbl, const uint32_t **parents)
{
	if (sdcc < 1 || sdcc > 2 || gcc_map())
		return -1;
	if (sdcc == 1) {
		*rcgr = GCC_SDCC1_APPS_RCGR;
		*tbl = sdcc1_ftbl;
		*ntbl = nitems(sdcc1_ftbl);
		*parents = sdcc1_parents;
	} else {
		*rcgr = GCC_SDCC2_APPS_RCGR;
		*tbl = sdcc2_ftbl;
		*ntbl = nitems(sdcc2_ftbl);
		*parents = sdcc2_parents;
	}
	return 0;
}

/*
 * Set the SDCC apps clock to the highest table rate <= want_hz
 * (Linux uses floor semantics here too).  The previous register
 * contents are saved for qcgcc_sdcc_restore().  Returns the rate
 * actually selected, 0 on error.
 */
uint32_t
qcgcc_sdcc_rate(int sdcc, uint32_t want_hz)
{
	uint32_t rcgr;
	const struct sdcc_ftbl *tbl;
	const uint32_t *parents;
	int ntbl, bi = -1;

	if (sdcc_setup(sdcc, &rcgr, &tbl, &ntbl, &parents))
		return 0;
	for (int i = 0; i < ntbl; i++)
		if (tbl[i].hz <= want_hz)
			bi = i;
	if (bi < 0)
		bi = 0;

	for (int i = 0; i < 8; i++)
		sdcc_saved[sdcc - 1][i] = mmio_read32(gcc + rcgr + 4 * i);
	sdcc_saved_ok[sdcc - 1] = 1;

	uint32_t r = rcgr;
	if (tbl[bi].n) {
		mmio_write32(gcc + r + 8, tbl[bi].m & SDCC_MND_MASK);
		mmio_write32(gcc + r + 0xc,
		    ~(tbl[bi].n - tbl[bi].m) & SDCC_MND_MASK);
		mmio_write32(gcc + r + 0x10, ~tbl[bi].n & SDCC_MND_MASK);
	}
	uint32_t cfg = mmio_read32(gcc + r + 4);
	cfg &= ~((7U << 8) | 0x1fU | (3U << 12));
	cfg |= ((uint32_t)tbl[bi].src << 8) | tbl[bi].hid;
	if (tbl[bi].n && tbl[bi].m != tbl[bi].n)
		cfg |= 2U << 12;		/* M/N mode, as qcgcc_qup_enable */
	mmio_write32(gcc + r + 4, cfg);
	mmio_write32(gcc + r, mmio_read32(gcc + r) | RCG_CMD_UPDATE);
	if (wait_clear(gcc + r, RCG_CMD_UPDATE, "sdcc rcg update"))
		return 0;
	return tbl[bi].hz;
}

/* Current apps clock rate in Hz, 0 when it cannot be determined. */
uint32_t
qcgcc_sdcc_cur(int sdcc)
{
	uint32_t rcgr;
	const struct sdcc_ftbl *tbl;
	const uint32_t *parents;
	int ntbl, cfg, src, hid, mode;
	uint64_t rate;

	if (sdcc_setup(sdcc, &rcgr, &tbl, &ntbl, &parents))
		return 0;
	cfg = mmio_read32(gcc + rcgr + 4);
	src = (cfg >> 8) & 7;
	hid = cfg & 0x1f;
	mode = (cfg >> 12) & 3;
	if (src >= 8 || parents[src] == 0)
		return 0;
	rate = parents[src];
	if (hid)
		rate = rate * 2 / (hid + 1);
	if (mode) {
		uint32_t m = mmio_read32(gcc + rcgr + 8) & SDCC_MND_MASK;
		uint32_t n = ~mmio_read32(gcc + rcgr + 0x10) & SDCC_MND_MASK;
		if (n)
			rate = rate * m / n;
	}
	return (uint32_t)rate;
}

/* Restore the register contents saved by the last qcgcc_sdcc_rate(). */
void
qcgcc_sdcc_restore(int sdcc)
{
	uint32_t rcgr;
	const struct sdcc_ftbl *tbl;
	const uint32_t *parents;
	int ntbl;

	if (sdcc_setup(sdcc, &rcgr, &tbl, &ntbl, &parents) ||
	    !sdcc_saved_ok[sdcc - 1])
		return;
	for (int i = 0; i < 8; i++)
		mmio_write32(gcc + rcgr + 4 * i, sdcc_saved[sdcc - 1][i]);
	sdcc_saved_ok[sdcc - 1] = 0;
}
