/*
 * ARM SMMU-500 (Qualcomm apps SMMU): route one stream ID around
 * translation, so a DMA master (the USB controller) can use physical
 * addresses.  Same idea as U-Boot's Qualcomm SMMU bypass driver.
 */
#include <sys/systm.h>
#include <machine/cpufunc.h>
#include <machine/pmap.h>
#include <dev/ofw/fdt.h>
#include <dev/ofw/openfirm.h>
#include <dev/qcom/qcom.h>

#define SMMU_SCR0		0x000
#define  SCR0_CLIENTPD		(1U << 0)
#define  SCR0_USFCFG		(1U << 10)
#define SMMU_IDR0		0x020
#define SMMU_IDR1		0x024
#define CB_SCTLR		0x000
#define  SCTLR_M		(1U << 0)
#define SMMU_SMR(n)		(0x800 + 4 * (n))
#define  SMR_VALID		(1U << 31)
#define SMMU_S2CR(n)		(0xc00 + 4 * (n))
#define  S2CR_TYPE_BYPASS	(1U << 16)
#define  S2CR_TYPE_MASK		(3U << 16)

int
qcsmmu_bypass(int phandle, uint32_t sid)
{
	int node = OF_getnodebyphandle(phandle);
	struct fdt_reg reg;
	vaddr_t s;
	uint32_t scr0, nsmr;
	int freeidx = -1;

	if (node == 0 || fdt_get_reg(fdt_node(node), 0, &reg))
		return -1;
	s = pmap_mapdev(reg.addr, reg.size);
	scr0 = mmio_read32(s + SMMU_SCR0);
	nsmr = mmio_read32(s + SMMU_IDR0) & 0xff;
	printf("smmu: scr0 %#x, %u stream match groups\n", scr0, nsmr);
	if (scr0 & SCR0_CLIENTPD)
		return 0;		/* SMMU globally bypassed */

	for (uint32_t i = 0; i < nsmr; i++) {
		uint32_t smr = mmio_read32(s + SMMU_SMR(i));
		if (!(smr & SMR_VALID)) {
			if (freeidx < 0)
				freeidx = i;
			continue;
		}
		uint32_t id = smr & 0x7fff, mask = (smr >> 16) & 0x7fff;
		if (((id ^ sid) & ~mask) == 0) {
			uint32_t s2 = mmio_read32(s + SMMU_S2CR(i));
			uint32_t type = (s2 & S2CR_TYPE_MASK) >> 16;
			printf("smmu: sid %#x matched smr%u (%#x), s2cr %#x\n",
			    sid, i, smr, s2);
			if (type != 0)
				return 0;	/* already bypass (or fault) */
			/*
			 * Translating context: the hypervisor owns the stream
			 * mapping, so leave it and turn the context bank's
			 * translation off instead (what U-Boot does).
			 */
			uint32_t idr1 = mmio_read32(s + SMMU_IDR1);
			size_t pg = (idr1 & (1U << 31)) ? 0x10000 : 0x1000;
			size_t npg = 1UL << (((idr1 >> 28) & 7) + 1);
			uint32_t cb = s2 & 0xff;
			vaddr_t cbr = s + npg * pg + cb * pg;
			if (npg * pg + (cb + 1) * pg > reg.size) {
				printf("smmu: context bank %u outside map\n", cb);
				return -1;
			}
			uint32_t sctlr = mmio_read32(cbr + CB_SCTLR);
			mmio_write32(cbr + CB_SCTLR, sctlr & ~SCTLR_M);
			dsb_sy();
			printf("smmu: cb%u sctlr %#x -> %#x (translation off)\n",
			    cb, sctlr, mmio_read32(cbr + CB_SCTLR));
			return 0;
		}
	}
	if (!(scr0 & SCR0_USFCFG))
		return 0;		/* unmatched streams already bypass */
	if (freeidx < 0) {
		printf("smmu: no free stream match register\n");
		return -1;
	}
	mmio_write32(s + SMMU_S2CR(freeidx), S2CR_TYPE_BYPASS);
	mmio_write32(s + SMMU_SMR(freeidx), SMR_VALID | (sid & 0x7fff));
	dsb_sy();
	printf("smmu: sid %#x -> smr%d bypass\n", sid, freeidx);
	return 0;
}
