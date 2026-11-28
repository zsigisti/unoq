/*
 * Qualcomm QMP USB3 PHY of the QCM2290 (UNO Q): the SuperSpeed half of
 * the USB-C port.  Init tables and sequence from Linux
 * phy-qcom-qmp-usbc.c (qcm2290_usb3phy_cfg), generated from its source.
 *
 * Only lane pair 0 is wired on this board: the ANX7625 in front of the
 * connector does the plug-flip crossbar itself, so the PHY's own port
 * select stays fixed (normal orientation).
 */
#include <sys/systm.h>
#include <machine/cpufunc.h>
#include <machine/pmap.h>
#include <dev/ofw/fdt.h>
#include <dev/ofw/openfirm.h>
#include <dev/qcom/qcom.h>

struct qmpreg { uint16_t reg; uint8_t val; };

/* block offsets inside the PHY */
#define SERDES		0x000
#define TX		0x200
#define RX		0x400
#define TX2		0x600
#define RX2		0x800
#define PCS_MISC	0xa00
#define PCS		0xc00

/* PCS registers (QPHY_V3_PCS_*) */
#define PCS_SW_RESET		0x000
#define  SW_RESET		(1U << 0)
#define PCS_POWER_DOWN_CONTROL	0x004
#define  SW_PWRDN		(1U << 0)
#define PCS_START_CONTROL	0x008
#define  SERDES_START		(1U << 0)
#define  PCS_START		(1U << 1)
#define PCS_STATUS		0x174
#define  PHYSTATUS		(1U << 6)
#define PCS_AUTONOMOUS_MODE_CTRL 0x0d8
#define PCS_LFPS_RXTERM_IRQ_CLEAR 0x0dc
#define  IRQ_CLEAR		(1U << 0)

/* PCS_MISC: software port select (Linux SW_PORTSELECT_*) */
#define SW_PORTSELECT_VAL	(1U << 0)
#define SW_PORTSELECT_MUX	(1U << 1)

static const struct qmpreg serdes_tbl[] = {
	{ 0x0ac, 0x14 },	/* QSERDES_V2_COM_SYSCLK_EN_SEL */
	{ 0x034, 0x08 },	/* QSERDES_V2_COM_BIAS_EN_CLKBUFLR_EN */
	{ 0x174, 0x30 },	/* QSERDES_V2_COM_CLK_SELECT */
	{ 0x03c, 0x06 },	/* QSERDES_V2_COM_SYS_CLK_CTRL */
	{ 0x0b4, 0x00 },	/* QSERDES_V2_COM_RESETSM_CNTRL */
	{ 0x0b8, 0x08 },	/* QSERDES_V2_COM_RESETSM_CNTRL2 */
	{ 0x070, 0x0f },	/* QSERDES_V2_COM_BG_TRIM */
	{ 0x19c, 0x01 },	/* QSERDES_V2_COM_SVS_MODE_CLK_SEL */
	{ 0x178, 0x00 },	/* QSERDES_V2_COM_HSCLK_SEL */
	{ 0x0d0, 0x82 },	/* QSERDES_V2_COM_DEC_START_MODE0 */
	{ 0x0dc, 0x55 },	/* QSERDES_V2_COM_DIV_FRAC_START1_MODE0 */
	{ 0x0e0, 0x55 },	/* QSERDES_V2_COM_DIV_FRAC_START2_MODE0 */
	{ 0x0e4, 0x03 },	/* QSERDES_V2_COM_DIV_FRAC_START3_MODE0 */
	{ 0x078, 0x0b },	/* QSERDES_V2_COM_CP_CTRL_MODE0 */
	{ 0x084, 0x16 },	/* QSERDES_V2_COM_PLL_RCTRL_MODE0 */
	{ 0x090, 0x28 },	/* QSERDES_V2_COM_PLL_CCTRL_MODE0 */
	{ 0x108, 0x80 },	/* QSERDES_V2_COM_INTEGLOOP_GAIN0_MODE0 */
	{ 0x10c, 0x00 },	/* QSERDES_V2_COM_INTEGLOOP_GAIN1_MODE0 */
	{ 0x184, 0x0a },	/* QSERDES_V2_COM_CORECLK_DIV */
	{ 0x04c, 0x15 },	/* QSERDES_V2_COM_LOCK_CMP1_MODE0 */
	{ 0x050, 0x34 },	/* QSERDES_V2_COM_LOCK_CMP2_MODE0 */
	{ 0x054, 0x00 },	/* QSERDES_V2_COM_LOCK_CMP3_MODE0 */
	{ 0x0c8, 0x00 },	/* QSERDES_V2_COM_LOCK_CMP_EN */
	{ 0x18c, 0x00 },	/* QSERDES_V2_COM_CORE_CLK_EN */
	{ 0x0cc, 0x00 },	/* QSERDES_V2_COM_LOCK_CMP_CFG */
	{ 0x128, 0x00 },	/* QSERDES_V2_COM_VCO_TUNE_MAP */
	{ 0x00c, 0x0a },	/* QSERDES_V2_COM_BG_TIMER */
	{ 0x010, 0x01 },	/* QSERDES_V2_COM_SSC_EN_CENTER */
	{ 0x01c, 0x31 },	/* QSERDES_V2_COM_SSC_PER1 */
	{ 0x020, 0x01 },	/* QSERDES_V2_COM_SSC_PER2 */
	{ 0x014, 0x00 },	/* QSERDES_V2_COM_SSC_ADJ_PER1 */
	{ 0x018, 0x00 },	/* QSERDES_V2_COM_SSC_ADJ_PER2 */
	{ 0x024, 0xde },	/* QSERDES_V2_COM_SSC_STEP_SIZE1 */
	{ 0x028, 0x07 },	/* QSERDES_V2_COM_SSC_STEP_SIZE2 */
	{ 0x048, 0x0f },	/* QSERDES_V2_COM_PLL_IVCO */
	{ 0x194, 0x06 },	/* QSERDES_V2_COM_CMN_CONFIG */
	{ 0x100, 0x80 },	/* QSERDES_V2_COM_INTEGLOOP_INITVAL */
	{ 0x0a8, 0x01 },	/* QSERDES_V2_COM_BIAS_EN_CTRL_BY_PSM */
};
static const struct qmpreg tx_tbl[] = {
	{ 0x060, 0x10 },	/* QSERDES_V3_TX_HIGHZ_DRVR_EN */
	{ 0x0a4, 0x12 },	/* QSERDES_V3_TX_RCV_DETECT_LVL_2 */
	{ 0x08c, 0xc6 },	/* QSERDES_V3_TX_LANE_MODE_1 */
	{ 0x044, 0x00 },	/* QSERDES_V3_TX_RES_CODE_LANE_OFFSET_TX */
	{ 0x048, 0x00 },	/* QSERDES_V3_TX_RES_CODE_LANE_OFFSET_RX */
};
static const struct qmpreg rx_tbl[] = {
	{ 0x030, 0x0b },	/* QSERDES_V3_RX_UCDR_FASTLOCK_FO_GAIN */
	{ 0x044, 0x80 },	/* QSERDES_V3_RX_UCDR_PI_CONTROLS */
	{ 0x03c, 0x00 },	/* QSERDES_V3_RX_UCDR_FASTLOCK_COUNT_LOW */
	{ 0x040, 0x00 },	/* QSERDES_V3_RX_UCDR_FASTLOCK_COUNT_HIGH */
	{ 0x008, 0x0a },	/* QSERDES_V3_RX_UCDR_FO_GAIN */
	{ 0x014, 0x06 },	/* QSERDES_V3_RX_UCDR_SO_GAIN */
	{ 0x034, 0x75 },	/* QSERDES_V3_RX_UCDR_SO_SATURATION_AND_ENABLE */
	{ 0x0d4, 0x02 },	/* QSERDES_V3_RX_RX_EQU_ADAPTOR_CNTRL2 */
	{ 0x0d8, 0x4e },	/* QSERDES_V3_RX_RX_EQU_ADAPTOR_CNTRL3 */
	{ 0x0dc, 0x18 },	/* QSERDES_V3_RX_RX_EQU_ADAPTOR_CNTRL4 */
	{ 0x0f8, 0x77 },	/* QSERDES_V3_RX_RX_EQ_OFFSET_ADAPTOR_CNTRL1 */
	{ 0x0fc, 0x80 },	/* QSERDES_V3_RX_RX_OFFSET_ADAPTOR_CNTRL2 */
	{ 0x0c0, 0x0a },	/* QSERDES_V3_RX_VGA_CAL_CNTRL2 */
	{ 0x104, 0x03 },	/* QSERDES_V3_RX_SIGDET_CNTRL */
	{ 0x10c, 0x16 },	/* QSERDES_V3_RX_SIGDET_DEGLITCH_CNTRL */
	{ 0x100, 0x00 },	/* QSERDES_V3_RX_SIGDET_ENABLES */
	{ 0x164, 0x00 },	/* QSERDES_V3_RX_RX_MODE_00 */
};
static const struct qmpreg pcs_tbl[] = {
	{ 0x00c, 0x9f },	/* QPHY_V3_PCS_TXMGN_V0 */
	{ 0x024, 0x17 },	/* QPHY_V3_PCS_TXDEEMPH_M6DB_V0 */
	{ 0x028, 0x0f },	/* QPHY_V3_PCS_TXDEEMPH_M3P5DB_V0 */
	{ 0x0c8, 0x83 },	/* QPHY_V3_PCS_FLL_CNTRL2 */
	{ 0x0c4, 0x02 },	/* QPHY_V3_PCS_FLL_CNTRL1 */
	{ 0x0cc, 0x09 },	/* QPHY_V3_PCS_FLL_CNT_VAL_L */
	{ 0x0d0, 0xa2 },	/* QPHY_V3_PCS_FLL_CNT_VAL_H_TOL */
	{ 0x0d4, 0x85 },	/* QPHY_V3_PCS_FLL_MAN_CODE */
	{ 0x080, 0xd1 },	/* QPHY_V3_PCS_LOCK_DETECT_CONFIG1 */
	{ 0x084, 0x1f },	/* QPHY_V3_PCS_LOCK_DETECT_CONFIG2 */
	{ 0x088, 0x47 },	/* QPHY_V3_PCS_LOCK_DETECT_CONFIG3 */
	{ 0x0b8, 0x75 },	/* QPHY_V3_PCS_RXEQTRAINING_WAIT_TIME */
	{ 0x0bc, 0x13 },	/* QPHY_V3_PCS_RXEQTRAINING_RUN_TIME */
	{ 0x0b0, 0x86 },	/* QPHY_V3_PCS_LFPS_TX_ECSTART_EQTLOCK */
	{ 0x0a0, 0x04 },	/* QPHY_V3_PCS_PWRUP_RESET_DLY_TIME_AUXCLK */
	{ 0x08c, 0x44 },	/* QPHY_V3_PCS_TSYNC_RSYNC_TIME */
	{ 0x070, 0xe7 },	/* QPHY_V3_PCS_RCVR_DTCT_DLY_P1U2_L */
	{ 0x074, 0x03 },	/* QPHY_V3_PCS_RCVR_DTCT_DLY_P1U2_H */
	{ 0x078, 0x40 },	/* QPHY_V3_PCS_RCVR_DTCT_DLY_U3_L */
	{ 0x07c, 0x00 },	/* QPHY_V3_PCS_RCVR_DTCT_DLY_U3_H */
	{ 0x1d8, 0x88 },	/* QPHY_V3_PCS_RX_SIGDET_LVL */
};

static void
setbits(vaddr_t r, uint32_t b)
{
	mmio_write32(r, mmio_read32(r) | b);
	(void)mmio_read32(r);
}

static void
clrbits(vaddr_t r, uint32_t b)
{
	mmio_write32(r, mmio_read32(r) & ~b);
	(void)mmio_read32(r);
}

static void
load(vaddr_t base, const struct qmpreg *t, unsigned n)
{
	for (unsigned i = 0; i < n; i++)
		mmio_write32(base + t[i].reg, t[i].val);
}

/*
 * Power the PHY up and start it.  Returns 0 once the PCS reports the
 * PIPE interface ready; then the DWC3 can be run at SuperSpeed.
 */
int
qmpphy_init(int node)
{
	struct fdt_reg reg;
	vaddr_t b;
	uint32_t v;
	int i;

	if (fdt_get_reg(fdt_node(node), 0, &reg))
		return -1;
	b = pmap_mapdev(reg.addr, reg.size);

	/* supplies are boot-on; ask the RPM anyway when it is there */
	qcrpm_supply_enable(node, "vdda-phy");
	qcrpm_supply_enable(node, "vdda-pll");

	/* com_init: reset pulse, then the clocks (ahb2phy, ref, com_aux) */
	qcgcc_usb3phy_reset(1);
	delay(10);
	qcgcc_usb3phy_reset(0);
	delay(10);
	if (qcgcc_usb3phy_clocks() != 0)
		return -1;

	/* power_on */
	setbits(b + PCS + PCS_POWER_DOWN_CONTROL, SW_PWRDN);
	/* plug orientation: "qmpflip" selects the other lane pair (which
	 * one is live depends on the ANX7625's CC result) */
	mmio_write32(b + PCS_MISC, SW_PORTSELECT_MUX |
	    (cmdline_get("qmpflip") ? SW_PORTSELECT_VAL : 0));
	{
		/* TCSR VLS clamp (qcom,tcsr-reg): 1 = pads clamped for
		 * autonomous mode; must be 0 in normal operation */
		vaddr_t t = pmap_mapdev(0x3cb000, 0x1000);
		uint32_t c = mmio_read32(t + 0x244);
		printf("qmpphy: tcsr clamp %#x%s\n", c, c ? ", clearing" : "");
		if (c)
			mmio_write32(t + 0x244, 0);
	}
	load(b + SERDES, serdes_tbl, nitems(serdes_tbl));
	qcgcc_usb3phy_pipe(1);
	load(b + TX, tx_tbl, nitems(tx_tbl));
	load(b + RX, rx_tbl, nitems(rx_tbl));
	load(b + TX2, tx_tbl, nitems(tx_tbl));
	load(b + RX2, rx_tbl, nitems(rx_tbl));
	load(b + PCS, pcs_tbl, nitems(pcs_tbl));
	clrbits(b + PCS + PCS_SW_RESET, SW_RESET);
	setbits(b + PCS + PCS_START_CONTROL, SERDES_START | PCS_START);

	for (i = 0; i < 50; i++) {		/* Linux: 10 ms */
		v = mmio_read32(b + PCS + PCS_STATUS);
		if (!(v & PHYSTATUS))
			break;
		delay(200);
	}
	if (v & PHYSTATUS) {
		printf("qmpphy: PIPE not ready (pcs status %#x)\n", v);
		qcgcc_usb3phy_pipe(0);
		setbits(b + PCS + PCS_SW_RESET, SW_RESET);
		clrbits(b + PCS + PCS_START_CONTROL, SERDES_START | PCS_START);
		clrbits(b + PCS + PCS_POWER_DOWN_CONTROL, SW_PWRDN);
		return -1;
	}

	/* normal (not autonomous) mode, LFPS/rx-term interrupt cleared */
	clrbits(b + PCS + PCS_AUTONOMOUS_MODE_CTRL, 0x13);
	setbits(b + PCS + PCS_LFPS_RXTERM_IRQ_CLEAR, IRQ_CLEAR);
	clrbits(b + PCS + PCS_LFPS_RXTERM_IRQ_CLEAR, IRQ_CLEAR);
	printf("qmpphy: USB3 PHY up\n");
	return 0;
}
