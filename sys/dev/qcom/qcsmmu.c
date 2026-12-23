/*
 * ARM SMMU-500 (Qualcomm apps SMMU) for one DMA master (the USB
 * controller).  On QCM2290 a hypervisor owns the stream mapping, so the
 * reliable way to get physical DMA is the one Linux uses: keep the
 * firmware's stream->context-bank mapping and program that context bank
 * with our own stage-1 identity page tables (IOVA == PA, 1 GiB blocks).
 *
 *   smmu=cboff    (default) turn the context bank's translation off;
 *                 the only mode the QCM2290 hypervisor tolerates
 *   smmu=ident    identity stage-1 tables (SoC crash dump on first DMA)
 *   smmu=s2bypass rewrite the stream mapping to bypass (crash dump)
 */
#include <sys/systm.h>
#include <machine/cpufunc.h>
#include <machine/pmap.h>
#include <machine/pte.h>
#include <dev/ofw/fdt.h>
#include <dev/ofw/openfirm.h>
#include <dev/qcom/qcom.h>
#include <uvm/uvm_page.h>

#define SMMU_SCR0		0x000
#define  SCR0_CLIENTPD		(1U << 0)
#define  SCR0_USFCFG		(1U << 10)
#define SMMU_IDR0		0x020
#define SMMU_IDR1		0x024
#define SMMU_SMR(n)		(0x800 + 4 * (n))
#define  SMR_VALID		(1U << 31)
#define SMMU_S2CR(n)		(0xc00 + 4 * (n))
#define  S2CR_TYPE_BYPASS	(1U << 16)
#define  S2CR_TYPE_MASK		(3U << 16)
/* global register space 1 */
#define GR1_CBAR(n)		(0x000 + 4 * (n))
#define GR1_CBA2R(n)		(0x800 + 4 * (n))
#define  CBA2R_VA64		(1U << 0)
/* context bank */
#define CB_SCTLR		0x000
#define  SCTLR_M		(1U << 0)
#define  SCTLR_TRE		(1U << 1)
#define  SCTLR_AFE		(1U << 2)
#define  SCTLR_CFRE		(1U << 5)
#define  SCTLR_CFIE		(1U << 6)
#define CB_TCR2			0x010
#define CB_TTBR0		0x020
#define CB_TTBR1		0x028
#define CB_TCR			0x030
#define CB_CONTEXTIDR		0x034
#define CB_MAIR0		0x038
#define CB_MAIR1		0x03c
#define CB_FSR			0x058
#define CB_FAR			0x060
#define CB_TLBIALL		0x618
#define CB_TLBSYNC		0x7f0
#define CB_TLBSTATUS		0x7f4

static vaddr_t	smmu, cbr;
static paddr_t	smmu_size;

static vaddr_t
cb_base(uint32_t cb)
{
	uint32_t idr1 = mmio_read32(smmu + SMMU_IDR1);
	size_t pg = (idr1 & (1U << 31)) ? 0x10000 : 0x1000;
	size_t npg = 1UL << (((idr1 >> 28) & 7) + 1);

	if (npg * pg + (cb + 1) * pg > smmu_size)
		return 0;
	return smmu + npg * pg + cb * pg;
}

static vaddr_t
gr1_base(void)
{
	uint32_t idr1 = mmio_read32(smmu + SMMU_IDR1);
	return smmu + ((idr1 & (1U << 31)) ? 0x10000 : 0x1000);
}

static void
cb_tlb_flush(void)
{
	mmio_write32(cbr + CB_TLBIALL, 0);
	mmio_write32(cbr + CB_TLBSYNC, 0);
	for (int i = 0; i < 100000 && (mmio_read32(cbr + CB_TLBSTATUS) & 1);
	    i++)
		delay(1);
}

/* Stage-1 identity map of all RAM with 1 GiB blocks in one L1 table. */
static int
cb_identity(uint32_t cb)
{
	paddr_t l1pa = uvm_page_alloc_pa(UVM_ZERO);
	uint64_t *l1 = (uint64_t *)PHYS_TO_DMAP(l1pa);
	uint32_t cbar = mmio_read32(gr1_base() + GR1_CBAR(cb));
	uint32_t cba2r = mmio_read32(gr1_base() + GR1_CBA2R(cb));

	printf("smmu: cb%u cbar %#x cba2r %#x sctlr %#x tcr %#x ttbr0 %#llx "
	    "fsr %#x\n", cb, cbar, cba2r, mmio_read32(cbr + CB_SCTLR),
	    mmio_read32(cbr + CB_TCR), mmio_read64(cbr + CB_TTBR0),
	    mmio_read32(cbr + CB_FSR));

	/* 0x0-0x3fffffff is MMIO; RAM lives at 1-4 GiB */
	for (int i = 1; i < 4; i++)
		l1[i] = ((uint64_t)i << L1_SHIFT) | ATTR_AF | ATTR_SH_IS |
		    ATTR_AP_URW | ATTR_IDX(0) | L1_BLOCK;
	dcache_wb_poc((vaddr_t)l1, PAGE_SIZE);

	mmio_write32(cbr + CB_SCTLR, 0);
	if (!(cba2r & CBA2R_VA64))
		mmio_write32(gr1_base() + GR1_CBA2R(cb), cba2r | CBA2R_VA64);
	mmio_write32(cbr + CB_MAIR0, 0xff);		/* attr0: WB normal */
	mmio_write32(cbr + CB_MAIR1, 0);
	/* T0SZ=25, IRGN0/ORGN0 WBWA, SH0 inner, TG0 4K, EPD1 */
	mmio_write32(cbr + CB_TCR, 25 | (1U << 8) | (1U << 10) | (3U << 12) |
	    (1U << 23));
	mmio_write32(cbr + CB_TCR2, 2);			/* PASize 40 bits */
	mmio_write64(cbr + CB_TTBR0, l1pa);
	mmio_write64(cbr + CB_TTBR1, 0);
	mmio_write32(cbr + CB_CONTEXTIDR, 0);
	mmio_write32(cbr + CB_FSR, 0xffffffff);	/* clear old faults */
	cb_tlb_flush();
	dsb_sy();
	mmio_write32(cbr + CB_SCTLR, SCTLR_M | SCTLR_TRE | SCTLR_AFE |
	    SCTLR_CFRE);
	dsb_sy();
	printf("smmu: cb%u identity map on (sctlr %#x, ttbr0 %#llx)\n", cb,
	    mmio_read32(cbr + CB_SCTLR), mmio_read64(cbr + CB_TTBR0));
	return 0;
}

/* Fault status of the USB context bank, for diagnostics. */
void
qcsmmu_report(void)
{
	if (cbr == 0)
		return;
	/* bits [10:9] are the fault format, not a fault */
	uint32_t fsr = mmio_read32(cbr + CB_FSR) & ~(3U << 9);
	if (fsr)
		printf("smmu: context fault fsr %#x far %#llx\n", fsr,
		    mmio_read64(cbr + CB_FAR));
	else
		printf("smmu: no context faults\n");
}

/* Map the SMMU once; the USB and eMMC paths share the mapping. */
static int
smmu_map(int phandle)
{
	int node = OF_getnodebyphandle(phandle);
	struct fdt_reg reg;

	if (smmu != 0)
		return 0;
	if (node == 0 || fdt_get_reg(fdt_node(node), 0, &reg))
		return -1;
	smmu = pmap_mapdev(reg.addr, reg.size);
	smmu_size = reg.size;
	return 0;
}

int
qcsmmu_bypass(int phandle, uint32_t sid)
{
	const char *mode = cmdline_get("smmu");
	uint32_t scr0, nsmr;
	int freeidx = -1;

	if (mode == NULL || *mode == 0)
		mode = "cboff";
	if (smmu_map(phandle) != 0)
		return -1;
	scr0 = mmio_read32(smmu + SMMU_SCR0);
	nsmr = mmio_read32(smmu + SMMU_IDR0) & 0xff;
	printf("smmu: scr0 %#x, %u stream match groups, mode %s\n", scr0, nsmr,
	    mode);
	if (scr0 & SCR0_CLIENTPD)
		return 0;		/* SMMU globally bypassed */

	for (uint32_t i = 0; i < nsmr; i++) {
		uint32_t smr = mmio_read32(smmu + SMMU_SMR(i));
		if (!(smr & SMR_VALID)) {
			if (freeidx < 0)
				freeidx = i;
			continue;
		}
		uint32_t id = smr & 0x7fff, mask = (smr >> 16) & 0x7fff;
		if (((id ^ sid) & ~mask) != 0)
			continue;
		uint32_t s2 = mmio_read32(smmu + SMMU_S2CR(i));
		uint32_t type = (s2 & S2CR_TYPE_MASK) >> 16;
		printf("smmu: sid %#x matched smr%u (%#x), s2cr %#x\n", sid, i,
		    smr, s2);
		if (type != 0)
			return 0;	/* already bypass (or fault) */
		if (strcmp(mode, "s2bypass") == 0) {
			mmio_write32(smmu + SMMU_S2CR(i),
			    (s2 & ~S2CR_TYPE_MASK) | S2CR_TYPE_BYPASS);
			return 0;
		}
		uint32_t cb = s2 & 0xff;
		if ((cbr = cb_base(cb)) == 0) {
			printf("smmu: context bank %u outside map\n", cb);
			return -1;
		}
		if (strcmp(mode, "cboff") == 0) {
			mmio_write32(cbr + CB_SCTLR,
			    mmio_read32(cbr + CB_SCTLR) & ~SCTLR_M);
			return 0;
		}
		return cb_identity(cb);
	}
	if (!(scr0 & SCR0_USFCFG))
		return 0;		/* unmatched streams already bypass */
	if (freeidx < 0) {
		printf("smmu: no free stream match register\n");
		return -1;
	}
	mmio_write32(smmu + SMMU_S2CR(freeidx), S2CR_TYPE_BYPASS);
	mmio_write32(smmu + SMMU_SMR(freeidx), SMR_VALID | (sid & 0x7fff));
	dsb_sy();
	printf("smmu: sid %#x -> smr%d bypass\n", sid, freeidx);
	return 0;
}

/*
 * wave1-emmc: make DMA from one stream reach physical addresses, the
 * conservative way only.  The one change ever made is the one proven on
 * this board for USB: clear SCTLR.M of the context bank the firmware
 * already mapped the stream to.  Stream mapping registers are never
 * written (a rewritten S2CR crashed the SoC on the first DMA).
 * Returns 0 when DMA should see physical memory, -1 when unknown; *cbp
 * gets the context bank for qcsmmu_cb_fault(), or -1.
 */
int
qcsmmu_dma_direct(int phandle, uint32_t sid, int *cbp)
{
	uint32_t scr0, nsmr;

	*cbp = -1;
	if (smmu_map(phandle) != 0)
		return -1;
	scr0 = mmio_read32(smmu + SMMU_SCR0);
	nsmr = mmio_read32(smmu + SMMU_IDR0) & 0xff;
	if (scr0 & SCR0_CLIENTPD) {
		printf("smmu: sid %#x: SMMU globally bypassed\n", sid);
		return 0;
	}
	for (uint32_t i = 0; i < nsmr; i++) {
		uint32_t smr = mmio_read32(smmu + SMMU_SMR(i));
		if (!(smr & SMR_VALID))
			continue;
		uint32_t id = smr & 0x7fff, mask = (smr >> 16) & 0x7fff;
		if (((id ^ sid) & ~mask) != 0)
			continue;
		uint32_t s2 = mmio_read32(smmu + SMMU_S2CR(i));
		uint32_t type = (s2 & S2CR_TYPE_MASK) >> 16;
		uint32_t cb = s2 & 0xff;
		printf("smmu: sid %#x matched smr%u (%#x), s2cr %#x\n", sid, i,
		    smr, s2);
		if (type == 1)
			return 0;		/* bypass */
		if (type != 0)
			return -1;		/* fault: DMA would abort */
		vaddr_t cr = cb_base(cb);
		if (cr == 0) {
			printf("smmu: context bank %u outside map\n", cb);
			return -1;
		}
		uint32_t sctlr = mmio_read32(cr + CB_SCTLR);
		if (sctlr & SCTLR_M) {
			mmio_write32(cr + CB_SCTLR, sctlr & ~SCTLR_M);
			dsb_sy();
		}
		printf("smmu: sid %#x cb%u sctlr %#x -> %#x\n", sid, cb, sctlr,
		    mmio_read32(cr + CB_SCTLR));
		if (mmio_read32(cr + CB_SCTLR) & SCTLR_M)
			return -1;		/* the write did not stick */
		*cbp = cb;
		return 0;
	}
	if (!(scr0 & SCR0_USFCFG)) {
		printf("smmu: sid %#x unmatched, unmatched streams bypass\n",
		    sid);
		return 0;
	}
	printf("smmu: sid %#x unmatched and unmatched streams fault\n", sid);
	return -1;
}

/*
 * The same for a stream the firmware has not mapped: a free stream match
 * register leads to a context bank nobody uses, with translation off.
 * (The hypervisor turns "bypass" into "fault", hence the detour; Linux
 * does the same on this chip.)
 */
int
qcsmmu_dma_new(int phandle, uint32_t sid, uint32_t mask)
{
	uint32_t nsmr, ncb, used[8] = { 0 };
	int s = -1, cb;
	vaddr_t cr;

	if (smmu_map(phandle) != 0)
		return -1;
	nsmr = mmio_read32(smmu + SMMU_IDR0) & 0xff;
	ncb = mmio_read32(smmu + SMMU_IDR1) & 0xff;
	for (uint32_t i = 0; i < nsmr; i++) {
		uint32_t s2 = mmio_read32(smmu + SMMU_S2CR(i));

		if (!(mmio_read32(smmu + SMMU_SMR(i)) & SMR_VALID)) {
			if (s < 0)
				s = (int)i;
		} else if ((s2 & S2CR_TYPE_MASK) == 0)
			used[(s2 & 0xff) / 32] |= 1U << (s2 & 31);
	}
	for (cb = (int)ncb - 1; cb >= 0; cb--)
		if (!(used[cb / 32] & 1U << (cb & 31)))
			break;
	if (s < 0 || cb < 0 || (cr = cb_base((uint32_t)cb)) == 0)
		return -1;
	mmio_write32(cr + CB_SCTLR, 0);
	mmio_write32(gr1_base() + GR1_CBAR(cb), 1U << 16); /* stage 1 only */
	dsb_sy();
	mmio_write32(smmu + SMMU_S2CR(s), (uint32_t)cb);
	mmio_write32(smmu + SMMU_SMR(s), SMR_VALID | (mask & 0x7fff) << 16 |
	    (sid & 0x7fff));
	dsb_sy();
	printf("smmu: sid %#x -> smr%d (%#x), s2cr %#x, cb%d sctlr %#x\n",
	    sid, s, mmio_read32(smmu + SMMU_SMR(s)),
	    mmio_read32(smmu + SMMU_S2CR(s)), cb, mmio_read32(cr + CB_SCTLR));
	return 0;
}

/* Context fault status of bank cb (fault format bits masked); 0: none. */
uint32_t
qcsmmu_cb_fault(int cb, uint64_t *far, int clear)
{
	vaddr_t cr;
	uint32_t fsr;

	if (cb < 0 || smmu == 0 || (cr = cb_base(cb)) == 0)
		return 0;
	fsr = mmio_read32(cr + CB_FSR) & ~(3U << 9);
	if (far)
		*far = fsr ? mmio_read64(cr + CB_FAR) : 0;
	if (clear && fsr)
		mmio_write32(cr + CB_FSR, fsr);	/* write-one-to-clear */
	return fsr;
}
