/*
 * Test front end for the SDHCI core under QEMU (boot option "sdhctest"
 * only): finds QEMU's sdhci-pci (1b36:0007) on the generic ECAM host of
 * the virt machine, gives it a BAR, initialises the eMMC model on it
 * (the board's firmware does that part on hardware) and hands it to
 * sdhc_attach_common(), so the very same PIO/ADMA2/self-check/fallback
 * code runs against an emulated controller.  No IOMMU: DMA is physical.
 *
 *   tools/qemu-run.sh with QEMU_EXTRA="-device sdhci-pci,... -device emmc"
 *   (see tests/emmc/qemu-emmc.sh)
 */
#include <sys/systm.h>
#include <sys/malloc.h>
#include <sys/device.h>
#include <machine/cpufunc.h>
#include <machine/pmap.h>
#include <dev/ofw/fdt.h>
#include <dev/ofw/openfirm.h>
#include <dev/sdmmc/sdhcreg.h>
#include <dev/sdmmc/sdhcvar.h>

#define PCI_ID		0x00
#define PCI_CMD		0x04
#define  PCI_CMD_MEM	(1 << 1)
#define  PCI_CMD_MASTER	(1 << 2)
#define PCI_BAR0	0x10

#define RCA		1

static int
emmc_init(struct sdhc *s)
{
	uint32_t r[4];
	int err;

	*(volatile uint8_t *)(s->base + SDHC_SOFTWARE_RESET) = RESET_ALL;
	for (int i = 0; i < 100000 &&
	    (*(volatile uint8_t *)(s->base + SDHC_SOFTWARE_RESET) & RESET_ALL);
	    i++)
		delay(1);
	/* status latches only for enabled bits; reset cleared them */
	*(volatile uint16_t *)(s->base + SDHC_NINTR_STATUS_EN) = 0xffff;
	*(volatile uint16_t *)(s->base + SDHC_EINTR_STATUS_EN) = 0xffff;
	*(volatile uint8_t *)(s->base + SDHC_POWER_CTL) = 0x0f;	/* 3.3 V, on */
	*(volatile uint16_t *)(s->base + SDHC_CLOCK_CTL) = 0x8000 | CLK_INT_EN;
	for (int i = 0; i < 100000 && !(*(volatile uint16_t *)(s->base +
	    SDHC_CLOCK_CTL) & CLK_INT_STABLE); i++)
		delay(1);
	*(volatile uint16_t *)(s->base + SDHC_CLOCK_CTL) |= CLK_SD_EN;
	*(volatile uint8_t *)(s->base + SDHC_TIMEOUT_CTL) = 0x0e;

	sdhc_cmd(s, 0, 0, CMD_RESP_NONE, NULL);		/* GO_IDLE */
	for (int i = 0;; i++) {				/* SEND_OP_COND */
		if ((err = sdhc_cmd(s, 1, 0x40ff8080, CMD_RESP_48, r)) == 0 &&
		    (r[0] & (1U << 31)))
			break;
		if (i < 3)
			printf("sdhctest: CMD1 err %d ocr %#x ps %#x clk %#x\n",
			    err, r[0], mmio_read32(s->base + 0x24),
			    *(volatile uint16_t *)(s->base + SDHC_CLOCK_CTL));
		if (i == 100)
			return ETIMEDOUT;
		delay(1000);
	}
	if ((err = sdhc_cmd(s, 2, 0, CMD_RESP_136 | CMD_CRC, r)) ||
	    (err = sdhc_cmd(s, 3, RCA << 16, CMD_RESP_48 | CMD_CRC | CMD_INDEX,
	    r)) ||
	    (err = sdhc_cmd(s, 7, RCA << 16, CMD_RESP_48_BUSY | CMD_CRC |
	    CMD_INDEX, r)) ||
	    (err = sdhc_cmd(s, 16, 512, CMD_RESP_48 | CMD_CRC | CMD_INDEX, r)))
		return err;
	return 0;
}

static int
sdhc_pcitest_attach(struct device *self, struct fdt_attach_args *fa)
{
	struct fdt_reg reg;
	uint32_t rg[7 * 4];
	uint64_t win_pci = 0, win_cpu = 0;
	vaddr_t ecam, cfg = 0;
	struct sdhc *s;
	int n;

	if (!cmdline_get("sdhctest"))
		return -1;
	printf("%s: sdhctest: looking for QEMU sdhci-pci\n", self->dv_xname);
	if (fdt_get_reg(fdt_node(fa->fa_node), 0, &reg))
		return -1;
	/* a 32-bit memory window: (pci.hi pci.mid pci.lo cpu.hi cpu.lo sz) */
	n = OF_getpropintarray(fa->fa_node, "ranges", rg, sizeof(rg)) / 4;
	for (int i = 0; i + 7 <= n; i += 7)
		if (((rg[i] >> 24) & 3) == 2) {
			win_pci = (uint64_t)rg[i + 1] << 32 | rg[i + 2];
			win_cpu = (uint64_t)rg[i + 3] << 32 | rg[i + 4];
			break;
		}
	if (win_cpu == 0) {
		printf("sdhctest: no 32-bit PCI memory window\n");
		return -1;
	}
	printf("sdhctest: ecam %#llx, window pci %#llx cpu %#llx\n",
	    (unsigned long long)reg.addr, (unsigned long long)win_pci,
	    (unsigned long long)win_cpu);
	ecam = pmap_mapdev(reg.addr, 1 << 20);		/* bus 0 */
	for (int dev = 0; dev < 32; dev++)
		if (mmio_read32(ecam + (dev << 15) + PCI_ID) == 0x00071b36) {
			cfg = ecam + (dev << 15);
			break;
		}
	if (cfg == 0) {
		printf("sdhctest: no sdhci-pci on bus 0\n");
		return -1;
	}
	uint32_t bar = mmio_read32(cfg + PCI_BAR0) & ~0xfU;
	if (bar == 0) {
		bar = (uint32_t)win_pci;
		mmio_write32(cfg + PCI_BAR0, bar);
	}
	mmio_write32(cfg + PCI_CMD, mmio_read32(cfg + PCI_CMD) |
	    PCI_CMD_MEM | PCI_CMD_MASTER);

	printf("sdhctest: sdhci-pci at %#lx, bar %#x\n", cfg - ecam, bar);
	s = malloc(sizeof(*s), M_DEVBUF, M_WAITOK | M_ZERO);
	strlcpy(s->name, "sdhctest", sizeof(s->name));
	s->base = pmap_mapdev(win_cpu + (bar - win_pci), 0x100);
	s->smmu_cb = -1;
	sdhc_parse_opts(s);
	if (emmc_init(s) != 0) {
		printf("sdhctest: eMMC init failed\n");
		free(s, M_DEVBUF, sizeof(*s));
		return -1;
	}
	if (sdhc_attach_common(s) != 0) {
		free(s, M_DEVBUF, sizeof(*s));
		return -1;
	}
	if (s->discard == 0)
		s->discard = ERASE_TRIM;	/* QEMU can, but doesn't say so */
	return 0;
}

static const char *const sdhc_pcitest_compat[] = { "pci-host-ecam-generic",
    NULL };
static const struct cfdriver sdhc_pcitest_cd = {
	"pcitest", sdhc_pcitest_compat, sizeof(struct device),
	sdhc_pcitest_attach, 0, 6, CD_DEFER | CD_QUIET
};
DRIVER(sdhc_pcitest_cd);
