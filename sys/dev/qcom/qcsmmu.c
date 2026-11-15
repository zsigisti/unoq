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
	s = pmap_mapdev(reg.addr, 0x1000);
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
			mmio_write32(s + SMMU_S2CR(i),
			    (s2 & ~S2CR_TYPE_MASK) | S2CR_TYPE_BYPASS);
			printf("smmu: sid %#x matched smr%u, set bypass\n",
			    sid, i);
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
