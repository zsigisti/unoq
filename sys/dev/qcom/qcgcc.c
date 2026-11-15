/*
 * Qualcomm QCM2290 global clock controller: just enough to power the
 * primary USB controller (offsets from Linux gcc-qcm2290.c).  Clock
 * sources are left as firmware set them except the two USB RCGs.
 */
#include <sys/systm.h>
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

void
qcgcc_qusb2_reset(int assert)
{
	if (gcc)
		mmio_write32(gcc + GCC_QUSB2PHY_PRIM_BCR, assert ? 1 : 0);
}
