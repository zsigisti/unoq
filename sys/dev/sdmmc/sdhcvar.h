/* SDHCI eMMC core (sdhc.c) and its bus front ends. */
#ifndef _DEV_SDMMC_SDHCVAR_H_
#define _DEV_SDMMC_SDHCVAR_H_
#include <sys/disk.h>
#include <dev/sdmmc/sdhcio.h>

struct sdhc {
	struct disk	dk;
	char		name[16];
	vaddr_t		base;

	/* boot options (emmc=rw,pio,verify,hs200,ddr52) */
	int		writable;
	int		opt_pio;	/* never try DMA */
	int		opt_verify;	/* read back every DMA write */
	int		opt_failcheck;	/* test: make the self-check fail */
	int		opt_mode;	/* 0 none, 1 HS, 2 DDR52, 3 HS200 */
	int		sdcc;		/* 1 or 2: which Qualcomm SDCC */
	uint32_t	dll_cfg;	/* DT qcom,dll-config (0: none) */
	uint32_t	ddr_cfg;	/* DT qcom,ddr-config (0: none) */

	/* DMA state */
	int		dma;		/* transfers use DMA now */
	int		dma_ok;		/* self-check passed */
	int		dma_dead;	/* runtime error: PIO for good */
	int		dma64;
	int		v4;		/* host version 4 mode left on */
	int		desc_sz;
	uint8_t		*desc;		/* one page of ADMA2 descriptors */
	paddr_t		desc_pa;
	uint8_t		*bounce;	/* every DMA goes through here */
	paddr_t		bounce_pa;
	int		verify_left;
	int		inject;
	char		reason[64];
	struct sdhc_dmastat st;

	/*
	 * Front end: nonzero when the IOMMU logged a fault for this
	 * controller since the last call (clear: reset the status).
	 */
	int		(*iommu_fault)(struct sdhc *, int clear);
	void		(*diag)(struct sdhc *);	/* extra error registers */
	int		smmu_cb;
};

void	sdhc_parse_opts(struct sdhc *);
int	sdhc_cmd(struct sdhc *, int idx, uint32_t arg, int flags,
	    uint32_t *resp);
int	sdhc_attach_common(struct sdhc *);
#endif
