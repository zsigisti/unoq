/*
 * Qualcomm QUSB2 high-speed USB PHY (qcm2290 / sm6115 tuning from
 * Linux phy-qcom-qusb2.c).  Regulators are assumed on from firmware.
 */
#include <sys/systm.h>
#include <machine/cpufunc.h>
#include <machine/pmap.h>
#include <dev/ofw/fdt.h>
#include <dev/ofw/openfirm.h>
#include <dev/qcom/qcom.h>

#define QUSB2PHY_PLL_TEST		0x04
#define  CLK_REF_SEL			(1U << 7)
#define QUSB2PHY_PLL_TUNE		0x08
#define QUSB2PHY_PLL_USER_CTL1		0x0c
#define QUSB2PHY_PLL_USER_CTL2		0x10
#define QUSB2PHY_PLL_PWR_CTRL		0x18
#define QUSB2PHY_PLL_AUTOPGM_CTL1	0x1c
#define QUSB2PHY_PLL_STATUS		0x38
#define  PLL_LOCKED			(1U << 5)
#define QUSB2PHY_PORT_TUNE1		0x80
#define QUSB2PHY_PORT_TUNE2		0x84
#define QUSB2PHY_PORT_TUNE3		0x88
#define QUSB2PHY_PORT_TUNE4		0x8c
#define QUSB2PHY_PORT_TEST2		0x9c
#define QUSB2PHY_PORT_POWERDOWN		0xb4
#define  CLAMP_N_EN			(1U << 5)
#define  FREEZIO_N			(1U << 1)
#define  POWER_DOWN			(1U << 0)

static const struct { uint16_t reg; uint8_t val; } tbl[] = {
	{ QUSB2PHY_PORT_TUNE1, 0xf8 },
	{ QUSB2PHY_PORT_TUNE2, 0x53 },
	{ QUSB2PHY_PORT_TUNE3, 0x81 },
	{ QUSB2PHY_PORT_TUNE4, 0x17 },
	{ QUSB2PHY_PLL_TUNE, 0x30 },
	{ QUSB2PHY_PLL_USER_CTL1, 0x79 },
	{ QUSB2PHY_PLL_USER_CTL2, 0x21 },
	{ QUSB2PHY_PORT_TEST2, 0x14 },
	{ QUSB2PHY_PLL_AUTOPGM_CTL1, 0x9f },
	{ QUSB2PHY_PLL_PWR_CTRL, 0x00 },
};

int
qusb2phy_init(int node)
{
	struct fdt_reg reg;
	vaddr_t b;
	uint32_t v;

	if (fdt_get_reg(fdt_node(node), 0, &reg))
		return -1;
	b = pmap_mapdev(reg.addr, reg.size);

	qcgcc_qusb2_reset(1);
	delay(150);
	qcgcc_qusb2_reset(0);

	mmio_write32(b + QUSB2PHY_PORT_POWERDOWN,
	    mmio_read32(b + QUSB2PHY_PORT_POWERDOWN) |
	    CLAMP_N_EN | FREEZIO_N | POWER_DOWN);
	v = mmio_read32(b + QUSB2PHY_PLL_TEST);
	for (unsigned i = 0; i < nitems(tbl); i++)
		mmio_write32(b + tbl[i].reg, tbl[i].val);
	mmio_write32(b + QUSB2PHY_PORT_POWERDOWN,
	    mmio_read32(b + QUSB2PHY_PORT_POWERDOWN) & ~POWER_DOWN);
	delay(160);
	/* single-ended reference clock (the qcm2290 default) */
	mmio_write32(b + QUSB2PHY_PLL_TEST, v | CLK_REF_SEL);
	(void)mmio_read32(b + QUSB2PHY_PLL_TEST);
	delay(110);
	v = mmio_read8(b + QUSB2PHY_PLL_STATUS);
	if (!(v & PLL_LOCKED)) {
		printf("qusb2: PLL did not lock (status %#x)\n", v);
		return -1;
	}
	printf("qusb2: PLL locked\n");
	return 0;
}
