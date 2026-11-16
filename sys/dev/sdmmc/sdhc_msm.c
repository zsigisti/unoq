/*
 * eMMC on the Qualcomm SDHCI ("qcom,sdhci-msm-v5"; UNO Q sdhc_1).
 *
 * U-Boot loaded us from this eMMC, so the controller is clocked and
 * the card is selected in transfer state with 512-byte blocks.  We keep
 * that state (no reset, no re-init) and move data by PIO through the
 * buffer data port: slower than DMA but independent of the SMMU.
 *
 * The eMMC holds Debian and the firmware partitions: writes are refused
 * unless the kernel command line contains "emmc=rw".
 */
#include <sys/systm.h>
#include <sys/malloc.h>
#include <sys/device.h>
#include <sys/buf.h>
#include <sys/disk.h>
#include <machine/cpufunc.h>
#include <machine/pmap.h>
#include <dev/ofw/fdt.h>
#include <dev/ofw/openfirm.h>

#define SDHC_BLOCK_SIZE		0x04
#define SDHC_BLOCK_COUNT	0x06
#define SDHC_ARGUMENT		0x08
#define SDHC_TRANSFER_MODE	0x0c
#define  TM_BLK_CNT_EN		(1 << 1)
#define  TM_AUTO_CMD12		(1 << 2)
#define  TM_READ		(1 << 4)
#define  TM_MULTI		(1 << 5)
#define SDHC_COMMAND		0x0e
#define  CMD_RESP_48		0x02
#define  CMD_RESP_48_BUSY	0x03
#define  CMD_CRC		(1 << 3)
#define  CMD_INDEX		(1 << 4)
#define  CMD_DATA		(1 << 5)
#define SDHC_RESPONSE		0x10
#define SDHC_DATA		0x20
#define SDHC_PRESENT_STATE	0x24
#define  PS_CMD_INHIBIT		(1 << 0)
#define  PS_DAT_INHIBIT		(1 << 1)
#define SDHC_NINTR_STATUS	0x30
#define  NI_CMD_COMPLETE	(1 << 0)
#define  NI_XFER_COMPLETE	(1 << 1)
#define  NI_BUF_WR_READY	(1 << 4)
#define  NI_BUF_RD_READY	(1 << 5)
#define  NI_ERROR		(1 << 15)
#define SDHC_EINTR_STATUS	0x32
#define SDHC_NINTR_STATUS_EN	0x34
#define SDHC_EINTR_STATUS_EN	0x36
#define SDHC_NINTR_SIGNAL_EN	0x38
#define SDHC_EINTR_SIGNAL_EN	0x3a
#define SDHC_SOFTWARE_RESET	0x2f
#define  RESET_CMD		(1 << 1)
#define  RESET_DAT		(1 << 2)

#define MMC_SEND_EXT_CSD	8
#define MMC_SEND_STATUS		13
#define MMC_READ_SINGLE		17
#define MMC_READ_MULTIPLE	18
#define MMC_WRITE_SINGLE	24
#define MMC_WRITE_MULTIPLE	25

struct sdhc {
	struct disk	dk;
	vaddr_t		base;
	int		writable;
};

static inline uint32_t rd4(struct sdhc *s, int r) { return mmio_read32(s->base + r); }
static inline void wr4(struct sdhc *s, int r, uint32_t v) { mmio_write32(s->base + r, v); }
static inline uint16_t rd2(struct sdhc *s, int r) { return *(volatile uint16_t *)(s->base + r); }
static inline void wr2(struct sdhc *s, int r, uint16_t v) { *(volatile uint16_t *)(s->base + r) = v; }
static inline void wr1(struct sdhc *s, int r, uint8_t v) { *(volatile uint8_t *)(s->base + r) = v; }
static inline uint8_t rd1(struct sdhc *s, int r) { return *(volatile uint8_t *)(s->base + r); }

static int
wait_status(struct sdhc *s, uint16_t bits, const char *what)
{
	for (int i = 0; i < 2000000; i++) {
		uint16_t st = rd2(s, SDHC_NINTR_STATUS);
		if (st & NI_ERROR) {
			uint16_t err = rd2(s, SDHC_EINTR_STATUS);
			printf("sdhc: %s: error status %#x\n", what, err);
			wr2(s, SDHC_EINTR_STATUS, err);
			wr2(s, SDHC_NINTR_STATUS, st);
			/* reset the CMD and DAT lines, not the card */
			wr1(s, SDHC_SOFTWARE_RESET, RESET_CMD | RESET_DAT);
			for (int j = 0; j < 100000 &&
			    (rd1(s, SDHC_SOFTWARE_RESET) & (RESET_CMD | RESET_DAT));
			    j++)
				delay(1);
			return EIO;
		}
		if (st & bits) {
			wr2(s, SDHC_NINTR_STATUS, st & bits);
			return 0;
		}
		if (i > 1000)
			delay(1);
	}
	printf("sdhc: %s: timeout\n", what);
	return ETIMEDOUT;
}

/* Issue a data command and move nblk 512-byte blocks by PIO. */
static int
sdhc_data_cmd(struct sdhc *s, int cmd, uint32_t arg, void *buf, int nblk,
    int writing)
{
	uint32_t *p = buf;
	uint16_t tm = writing ? 0 : TM_READ;
	int err;

	for (int i = 0; i < 1000000 &&
	    (rd4(s, SDHC_PRESENT_STATE) & (PS_CMD_INHIBIT | PS_DAT_INHIBIT)); i++)
		delay(1);
	wr2(s, SDHC_BLOCK_SIZE, 512);
	wr2(s, SDHC_BLOCK_COUNT, nblk);
	wr4(s, SDHC_ARGUMENT, arg);
	if (nblk > 1)
		tm |= TM_MULTI | TM_BLK_CNT_EN | TM_AUTO_CMD12;
	wr2(s, SDHC_TRANSFER_MODE, tm);
	wr2(s, SDHC_COMMAND, (cmd << 8) | CMD_DATA | CMD_CRC | CMD_INDEX |
	    CMD_RESP_48);
	if ((err = wait_status(s, NI_CMD_COMPLETE, "command")) != 0)
		return err;
	for (int b = 0; b < nblk; b++) {
		if ((err = wait_status(s, writing ? NI_BUF_WR_READY :
		    NI_BUF_RD_READY, "buffer")) != 0)
			return err;
		for (int w = 0; w < 128; w++) {
			if (writing)
				wr4(s, SDHC_DATA, *p++);
			else
				*p++ = rd4(s, SDHC_DATA);
		}
	}
	return wait_status(s, NI_XFER_COMPLETE, "transfer");
}

static void
sdhc_strategy(struct disk *dk, struct buf *bp)
{
	struct sdhc *s = dk->dk_softc;
	int writing = !(bp->b_flags & B_READ);
	int nblk = bp->b_bcount / 512, err = 0;
	char *data = bp->b_data;
	uint32_t sec = (uint32_t)bp->b_rawblkno;

	if (writing && !s->writable) {
		err = EROFS;
		goto done;
	}
	if (bp->b_bcount % 512) {
		err = EINVAL;
		goto done;
	}
	while (nblk > 0 && err == 0) {
		int n = MIN(nblk, 64);	/* 32 KiB per command */
		if (n == 1)
			err = sdhc_data_cmd(s, writing ? MMC_WRITE_SINGLE :
			    MMC_READ_SINGLE, sec, data, 1, writing);
		else
			err = sdhc_data_cmd(s, writing ? MMC_WRITE_MULTIPLE :
			    MMC_READ_MULTIPLE, sec, data, n, writing);
		sec += n;
		data += n * 512;
		nblk -= n;
	}
done:
	if (err) {
		bp->b_error = err;
		bp->b_flags |= B_ERROR;
	} else
		bp->b_resid = 0;
	biodone(bp);
}

static int
sdhc_attach(struct device *self, struct fdt_attach_args *fa)
{
	struct fdt_reg reg;
	struct sdhc *s;

	if (!OF_getpropbool(fa->fa_node, "non-removable") &&
	    !OF_is_compatible(fa->fa_node, "qcom,qcm2290-sdhci")) {
		printf("removable slot, skipped\n");
		return -1;
	}
	if (fdt_get_reg(fdt_node(fa->fa_node), 0, &reg))
		return -1;
	s = malloc(sizeof(*s), M_DEVBUF, M_WAITOK | M_ZERO);
	s->base = pmap_mapdev(reg.addr, reg.size);
	{
		const char *m = cmdline_get("emmc");
		s->writable = m && strcmp(m, "rw") == 0;
	}

	/* report status by polling; no interrupt signals */
	wr2(s, SDHC_NINTR_SIGNAL_EN, 0);
	wr2(s, SDHC_EINTR_SIGNAL_EN, 0);
	wr2(s, SDHC_NINTR_STATUS_EN, 0xffff);
	wr2(s, SDHC_EINTR_STATUS_EN, 0xffff);
	wr2(s, SDHC_NINTR_STATUS, 0xffff);
	wr2(s, SDHC_EINTR_STATUS, 0xffff);

	/* EXT_CSD: capacity (SEC_COUNT) of the user area */
	uint8_t *ext = malloc(512, M_TEMP, M_WAITOK | M_ZERO);
	if (sdhc_data_cmd(s, MMC_SEND_EXT_CSD, 0, ext, 1, 0) != 0) {
		printf("eMMC not responding (state left by firmware?)\n");
		free(ext, M_TEMP, 512);
		return -1;
	}
	uint32_t secs = ext[212] | ext[213] << 8 | ext[214] << 16 |
	    (uint32_t)ext[215] << 24;
	printf("eMMC, rev %d, %u MiB, %s\n", ext[192], secs / 2048,
	    s->writable ? "read-write" : "read-only (emmc=rw to allow writes)");
	free(ext, M_TEMP, 512);

	strlcpy(s->dk.dk_name, "sd", sizeof(s->dk.dk_name));
	s->dk.dk_secsize = 512;
	s->dk.dk_nsecs = secs;
	s->dk.dk_strategy = sdhc_strategy;
	s->dk.dk_softc = s;
	s->dk.dk_readonly = !s->writable;
	disk_attach(&s->dk);
	return 0;
}

static const char *const sdhc_compat[] = { "qcom,sdhci-msm-v5", NULL };
static const struct cfdriver sdhc_cd = {
	"sdhc", sdhc_compat, sizeof(struct device), sdhc_attach, 0, 6,
	CD_DEFER
};
DRIVER(sdhc_cd);
