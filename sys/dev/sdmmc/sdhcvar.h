/* SDHCI eMMC core (sdhc.c) and its bus front ends. */
#ifndef _DEV_SDMMC_SDHCVAR_H_
#define _DEV_SDMMC_SDHCVAR_H_
#include <sys/disk.h>
#include <sys/mutex.h>
#include <dev/sdmmc/sdhcio.h>

struct sdhc {
	struct disk	dk;
	char		name[16];
	vaddr_t		base;

	/* boot options (emmc=rw,pio,verify,keep,ddr52,hs200) */
	int		writable;
	int		opt_pio;	/* never try DMA */
	int		opt_verify;	/* read back every DMA write */
	int		opt_nocache;	/* leave the card's write cache off */
	int		opt_failcheck;	/* test: make the self-check fail */
	int		opt_nocq;	/* no command queue */
	int		opt_speed;	/* fastest bus mode to try */
#define	SPEED_KEEP	0	/* the firmware's (HS, 8-bit SDR) */
#define	SPEED_DDR52	1
#define	SPEED_HS200	2
#define	SPEED_HS400	3
	int		sdcc;		/* 1 or 2: which Qualcomm SDCC */
	/* front end: move the bus to the fastest mode up to opt_speed */
	void		(*bus_speed)(struct sdhc *, const uint8_t *ext);

	int		discard;	/* how to: ERASE_*, 0: not */
	int		cache;		/* the card's write cache is on */
	int		unflushed;	/* written since the last flush */

	/* DMA state */
	int		dma;		/* transfers use DMA now */
	int		dma_ok;		/* self-check passed */
	int		dma_dead;	/* runtime error: PIO for good */
	int		dma64;
	vaddr_t		cq_base;	/* CQHCI registers, 0: none */
	uint32_t	rca;		/* the card's address, 0: unknown */
	struct sdhc_cq	*cq;		/* sdhc_cq.c; NULL: not used */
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

	/*
	 * Waiting: sleepok is set while a request may sleep.  With an interrupt (the front end sets
	 * fdt_node, 0 = none, before sdhc_attach_common) the slow part of a wait sleeps until the
	 * controller signals; without one it polls, yielding the CPU.
	 */
	int		fdt_node;
	int		sleepok;
	int		irq;		/* interrupt established */
	struct mutex	imtx;		/* signal enables vs. sdhc_intr */
	uint64_t	nintr, nsleep, nslow;
};

void	sdhc_parse_opts(struct sdhc *);
int	sdhc_cmd(struct sdhc *, int idx, uint32_t arg, int flags,
	    uint32_t *resp);
int	sdhc_read_block(struct sdhc *, int cmd, uint32_t arg, void *buf,
	    int len);
int	sdhc_attach_common(struct sdhc *);
int	sdhc_ext_write(struct sdhc *, int index, int value);
void	sdhc_recover(struct sdhc *);
int	sdhc_dma_direct(struct sdhc *, struct buf *);
int	sdhc_check_read(struct sdhc *, uint32_t sec, void *, int nblk);
void	sdhc_cq_attach(struct sdhc *, const uint8_t *ext, uint32_t secs);
int	sdhc_cq_mode(struct sdhc *, int on);
int	sdhc_cq_read(struct disk *, struct buf **, int);
int	sdhc_cq_intr(struct sdhc *);
void	sdhc_msm_bus_speed(struct sdhc *, const uint8_t *ext);
#endif
