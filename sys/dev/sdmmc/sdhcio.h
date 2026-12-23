/*
 * eMMC driver controls on the raw disk device (emmcctl).  Shared with
 * userland: only <sys/ioccom.h> and fixed-width types.
 */
#ifndef _DEV_SDMMC_SDHCIO_H_
#define _DEV_SDMMC_SDHCIO_H_

#define SDHC_MODE_PIO	0
#define SDHC_MODE_DMA	1

struct sdhc_dmastat {
	int32_t		mode;		/* SDHC_MODE_*: what transfers use now */
	int32_t		dma_ok;		/* attach self-check passed */
	int32_t		dma_dead;	/* a runtime DMA error: PIO until reboot */
	int32_t		dma_bits;	/* 32 or 64; 0 without DMA */
	int32_t		desc_size;	/* ADMA2 descriptor bytes */
	int32_t		verify_left;	/* DMA writes still read back; -1 all */
	uint64_t	dma_cmds[2];	/* [0] reads, [1] writes */
	uint64_t	pio_cmds[2];
	uint64_t	dma_bytes[2];
	uint64_t	pio_bytes[2];
	uint64_t	dma_errors;
	uint64_t	verified;	/* DMA writes read back and equal */
	char		reason[64];	/* why on PIO */
};

#define SDHCIOCGSTAT	_IOR('E', 1, struct sdhc_dmastat)
#define SDHCIOCSMODE	_IOW('E', 2, int)	/* SDHC_MODE_*, root only */
#define SDHCIOCINJECT	_IOW('E', 3, int)	/* 1: fail the next DMA command, 2: the next queued read */
#endif
