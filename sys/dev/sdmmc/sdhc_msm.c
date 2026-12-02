/*
 * eMMC on the Qualcomm SDHCI ("qcom,sdhci-msm-v5"; UNO Q sdhc_1).
 *
 * U-Boot loaded us from this eMMC, so the controller is clocked and
 * the card is selected in transfer state with 512-byte blocks.  We keep
 * that state (no reset, no re-init); sdhc.c moves the data, by ADMA2
 * once its self-check passed, by PIO otherwise.
 *
 * DMA and the SMMU: sdhc_1 is behind the apps SMMU (DT "iommus", stream
 * 0xc0 upstream).  The hypervisor owns the stream mapping; the only
 * change that worked for USB is clearing SCTLR.M of the context bank
 * the stream already maps to, and that is all qcsmmu_dma_direct() does.
 * Without an "iommus" property, or if the stream's state is not
 * understood, the driver stays on PIO.
 *
 * The eMMC holds Debian and the firmware partitions: writes are refused
 * unless the kernel command line has emmc=rw (emmc=rw,pio: no DMA).
 */
#include <sys/systm.h>
#include <sys/malloc.h>
#include <sys/device.h>
#include <machine/cpufunc.h>
#include <machine/pmap.h>
#include <dev/ofw/fdt.h>
#include <dev/ofw/openfirm.h>
#include <dev/qcom/qcom.h>
#include <dev/sdmmc/sdhcvar.h>

/* sdhci-msm v5 vendor registers in the "hc" space (sdhci-msm.c table) */
#define MSM_ADMA_ERR_ADDR0	0x214
#define MSM_ADMA_ERR_ADDR1	0x218

static int
msm_iommu_fault(struct sdhc *s, int clear)
{
	uint64_t far;
	uint32_t fsr = qcsmmu_cb_fault(s->smmu_cb, &far, clear);

	if (fsr)
		printf("%s: smmu cb%d fault fsr %#x far %#llx\n", s->name,
		    s->smmu_cb, fsr, (unsigned long long)far);
	return fsr != 0;
}

static void
msm_diag(struct sdhc *s)
{
	printf("%s: msm adma err addr %#x:%08x\n", s->name,
	    mmio_read32(s->base + MSM_ADMA_ERR_ADDR1),
	    mmio_read32(s->base + MSM_ADMA_ERR_ADDR0));
	if (s->smmu_cb >= 0)
		msm_iommu_fault(s, 0);
}

static int
sdhc_msm_attach(struct device *self, struct fdt_attach_args *fa)
{
	struct fdt_reg reg;
	struct sdhc *s;
	uint32_t iommu[3];

	if (!OF_getpropbool(fa->fa_node, "non-removable") &&
	    !OF_is_compatible(fa->fa_node, "qcom,qcm2290-sdhci")) {
		printf("removable slot, skipped\n");
		return -1;
	}
	if (fdt_get_reg(fdt_node(fa->fa_node), 0, &reg))
		return -1;
	s = malloc(sizeof(*s), M_DEVBUF, M_WAITOK | M_ZERO);
	strlcpy(s->name, self->dv_xname, sizeof(s->name));
	s->base = pmap_mapdev(reg.addr, reg.size);
	s->smmu_cb = -1;
	s->diag = msm_diag;
	sdhc_parse_opts(s);
	printf("Qualcomm SDHCI\n");

	/* which SDCC this is (Linux dts: sdhc_1=SDCC1 0x4744000, sdhc_2=SDCC2) */
	if (reg.addr == 0x4744000)
		s->sdcc = 1;
	else if (reg.addr == 0x4784000)
		s->sdcc = 2;
	s->dll_cfg = OF_getpropint(fa->fa_node, "qcom,dll-config", 0);
	s->ddr_cfg = OF_getpropint(fa->fa_node, "qcom,ddr-config", 0);
	{
		struct fdt_reg r;
		for (int i = 0; i < 4 &&
		    fdt_get_reg(fdt_node(fa->fa_node), i, &r) == 0; i++)
			printf("sdhc0: reg%d %#llx+%#llx\n", i,
			    (unsigned long long)r.addr,
			    (unsigned long long)r.size);
		printf("sdhc0: sdcc%d dll %#x ddr %#x sdclk %uHz\n",
		    s->sdcc, s->dll_cfg, s->ddr_cfg,
		    s->sdcc ? qcgcc_sdcc_cur(s->sdcc) : 0);
	}

	/* debug: which DT properties describe speed/voltage */
	{
		static const char *const props[] = {
		    "max-frequency", "vmmc-supply", "vqmmc-supply",
		    "no-1-8-v", "cap-mmc-highspeed", "mmc-ddr-1_8v",
		    "mmc-ddr-1_2v", "mmc-hs200-1_8v", "mmc-hs200-1_2v",
		    "mmc-hs400-1_8v", "mmc-hs400-1_2v", "no-mmc-hs400",
		    "supports-hs200", "bus-width", "cap-sd-highspeed",
		    "sd-uhs-*", "voltage-ranges", "keep-power-in-suspend",
		    NULL
		};
		char *data;
		for (int i = 0; props[i]; i++) {
			int len = fdt_node_property(fdt_node(fa->fa_node),
			    (char *)props[i], &data);
			if (len < 0)
				continue;
			printf("sdhc0: dt %s (%d bytes):", props[i], len);
			for (int j = 0; j < len && j < 32; j++)
				printf(" %02x", (uint8_t)data[j]);
			printf("\n");
		}
	}

	if (!s->opt_pio) {
		int len = OF_getpropintarray(fa->fa_node, "iommus", iommu,
		    sizeof(iommu));
		if (len < 8)
			strlcpy(s->reason, "no iommus property: SMMU state "
			    "unknown", sizeof(s->reason));
		else if (qcsmmu_dma_direct(iommu[0], iommu[1], &s->smmu_cb))
			snprintf(s->reason, sizeof(s->reason),
			    "SMMU stream %#x not usable", iommu[1]);
		else if (s->smmu_cb >= 0) {
			s->iommu_fault = msm_iommu_fault;
			qcsmmu_cb_fault(s->smmu_cb, NULL, 1);	/* old faults */
		}
	}
	if (sdhc_attach_common(s) != 0) {
		free(s, M_DEVBUF, sizeof(*s));
		return -1;
	}
	return 0;
}

static const char *const sdhc_msm_compat[] = { "qcom,sdhci-msm-v5", NULL };
static const struct cfdriver sdhc_msm_cd = {
	"sdhc", sdhc_msm_compat, sizeof(struct device), sdhc_msm_attach, 0, 6,
	CD_DEFER
};
DRIVER(sdhc_msm_cd);
