/*
 * SDHCI eMMC core: PIO and ADMA2 transfers on a card that firmware (or
 * a front end) has already brought to transfer state with 512-byte
 * blocks.  Status is polled; no interrupt is signalled.
 *
 * DMA is fail-safe by construction:
 *  - every DMA transfer goes through one physically contiguous bounce
 *    buffer, so the descriptors, alignment and cache maintenance are
 *    the same for every request and the attach self-check exercises
 *    exactly the runtime path;
 *  - DMA is used only after the self-check read the same blocks with
 *    PIO and DMA and found them equal (and no IOMMU fault);
 *  - a DMA error at runtime resets the data line, stops the card,
 *    retries the request by PIO and leaves DMA off until reboot;
 *  - the first DMA writes (all of them with emmc=verify) are read back
 *    by PIO and compared; a mismatch rewrites by PIO and turns DMA off.
 *
 * Boot option emmc=<list>, comma separated: "rw" allows writes, "pio"
 * never uses DMA, "verify" reads back every DMA write.
 */
#include <sys/systm.h>
#include <sys/malloc.h>
#include <sys/proc.h>
#include <sys/ioccom.h>
#include <sys/buf.h>
#include <sys/disk.h>
#include <machine/cpufunc.h>
#include <machine/pmap.h>
#include <uvm/uvm_page.h>
#include <dev/qcom/qcom.h>
#include <dev/sdmmc/sdhcreg.h>
#include <dev/sdmmc/sdhcvar.h>

#define PIO_BLKS	64		/* 32 KiB per PIO command (as before) */
#define BOUNCE_ORDER	6		/* 2^6 pages: 256 KiB */
#define BOUNCE_SIZE	(PAGE_SIZE << BOUNCE_ORDER)
#define DMA_BLKS	(BOUNCE_SIZE / 512)
#define SEG_MAX		(32 * 1024)	/* per descriptor; avoids "0 = 64K" */
#define VERIFY_WRITES	64		/* DMA writes read back after boot */
#define CHK_BLKS	256		/* self-check window: 128 KiB */

static inline uint32_t rd4(struct sdhc *s, int r) { return mmio_read32(s->base + r); }
static inline void wr4(struct sdhc *s, int r, uint32_t v) { mmio_write32(s->base + r, v); }
static inline uint16_t rd2(struct sdhc *s, int r) { return *(volatile uint16_t *)(s->base + r); }
static inline void wr2(struct sdhc *s, int r, uint16_t v) { *(volatile uint16_t *)(s->base + r) = v; }
static inline void wr1(struct sdhc *s, int r, uint8_t v) { *(volatile uint8_t *)(s->base + r) = v; }
static inline uint8_t rd1(struct sdhc *s, int r) { return *(volatile uint8_t *)(s->base + r); }

static int
opt_has(const char *list, const char *tok)
{
	size_t tl = strlen(tok);

	for (const char *p = list; p && *p;) {
		const char *e = strchr(p, ',');
		size_t l = e ? (size_t)(e - p) : strlen(p);
		if (l == tl && strncmp(p, tok, tl) == 0)
			return 1;
		p = e ? e + 1 : NULL;
	}
	return 0;
}

void
sdhc_parse_opts(struct sdhc *s)
{
	const char *m = cmdline_get("emmc");

	s->writable = opt_has(m, "rw");
	s->opt_pio = opt_has(m, "pio");
	s->opt_verify = opt_has(m, "verify");
	s->opt_failcheck = opt_has(m, "failcheck");
	s->opt_mode = opt_has(m, "hs200") ? 3 :
	    opt_has(m, "ddr52") ? 2 : opt_has(m, "hs") ? 1 : 0;
}

static int
reset_lines(struct sdhc *s, uint8_t which)
{
	wr1(s, SDHC_SOFTWARE_RESET, which);
	for (int j = 0; j < 100000; j++) {
		if (!(rd1(s, SDHC_SOFTWARE_RESET) & which))
			return 0;
		delay(1);
	}
	printf("%s: reset %#x did not finish\n", s->name, which);
	return ETIMEDOUT;
}

/*
 * Wait for one of `bits' in the normal interrupt status, ~2 s.  Any
 * error or a timeout resets the CMD and DAT lines (not the card): that
 * also stops a DMA engine still running, before anyone looks at or
 * frees its memory.
 */
static int
wait_status(struct sdhc *s, uint16_t bits, const char *what, int quiet)
{
	for (int i = 0; i < 2000000; i++) {
		uint16_t st = rd2(s, SDHC_NINTR_STATUS);
		if (st & NI_ERROR) {
			uint16_t err = rd2(s, SDHC_EINTR_STATUS);
			if (!quiet)
				printf("%s: %s: error status %#x\n", s->name,
				    what, err);
			wr2(s, SDHC_EINTR_STATUS, err);
			wr2(s, SDHC_NINTR_STATUS, st);
			reset_lines(s, RESET_CMD | RESET_DAT);
			return EIO;
		}
		if (st & bits) {
			wr2(s, SDHC_NINTR_STATUS, st & bits);
			return 0;
		}
		if (i > 1000)
			delay(1);
	}
	if (!quiet)
		printf("%s: %s: timeout\n", s->name, what);
	reset_lines(s, RESET_CMD | RESET_DAT);
	return ETIMEDOUT;
}

static int
wait_idle(struct sdhc *s)
{
	for (int i = 0; i < 1000000; i++) {
		if (!(rd4(s, SDHC_PRESENT_STATE) & (PS_CMD_INHIBIT |
		    PS_DAT_INHIBIT)))
			return 0;
		delay(1);
	}
	printf("%s: controller busy, resetting lines\n", s->name);
	reset_lines(s, RESET_CMD | RESET_DAT);
	return ETIMEDOUT;
}

/* Start a command; stale status bits are cleared first. */
static int
issue(struct sdhc *s, int cmd, uint32_t arg, uint16_t cflags, uint16_t tm,
    int nblk)
{
	int err;

	if ((err = wait_idle(s)) != 0)
		return err;
	wr2(s, SDHC_NINTR_STATUS, 0xffff);
	wr2(s, SDHC_EINTR_STATUS, 0xffff);
	if (nblk) {
		wr2(s, SDHC_BLOCK_SIZE, 512);
		wr2(s, SDHC_BLOCK_COUNT, nblk);
	}
	wr4(s, SDHC_ARGUMENT, arg);
	wr2(s, SDHC_TRANSFER_MODE, tm);
	wr2(s, SDHC_COMMAND, (cmd << 8) | cflags);
	return 0;
}

/* A command without data (front-end card init, recovery). */
int
sdhc_cmd(struct sdhc *s, int idx, uint32_t arg, int flags, uint32_t *resp)
{
	int err;

	if ((err = issue(s, idx, arg, flags, 0, 0)) != 0)
		return err;
	if ((err = wait_status(s, NI_CMD_COMPLETE, "command", 1)) != 0)
		return err;
	if (resp)
		for (int i = 0; i < 4; i++)
			resp[i] = rd4(s, SDHC_RESPONSE + 4 * i);
	if ((flags & 3) == CMD_RESP_48_BUSY)
		return wait_status(s, NI_XFER_COMPLETE, "busy", 1);
	return 0;
}

/*
 * After a failed data command: lines reset, then CMD12 in case the
 * card is still in a data state of a cut-short multi-block transfer.
 * In transfer state the eMMC ignores CMD12 (illegal command, no
 * response), which only costs a command timeout.  Then wait for the
 * card to release DAT0 (end of programming).
 */
static void
recover(struct sdhc *s)
{
	reset_lines(s, RESET_CMD | RESET_DAT);
	if (issue(s, MMC_STOP_TRANSMISSION, 0, CMD_RESP_48_BUSY | CMD_CRC |
	    CMD_INDEX, 0, 0) == 0 &&
	    wait_status(s, NI_CMD_COMPLETE, "stop", 1) == 0)
		wait_status(s, NI_XFER_COMPLETE, "stop busy", 1);
	for (int i = 0; i < 2000000 &&
	    !(rd4(s, SDHC_PRESENT_STATE) & PS_DAT0); i++)
		delay(1);
	reset_lines(s, RESET_CMD | RESET_DAT);
}

/* Issue a data command and move nblk 512-byte blocks by PIO. */
static int
pio_cmd(struct sdhc *s, int cmd, uint32_t arg, void *buf, int nblk,
    int writing)
{
	uint32_t *p = buf;
	uint16_t tm = writing ? 0 : TM_READ;
	int err;

	if (nblk > 1)
		tm |= TM_MULTI | TM_BLK_CNT_EN | TM_AUTO_CMD12;
	if ((err = issue(s, cmd, arg, CMD_DATA | CMD_CRC | CMD_INDEX |
	    CMD_RESP_48, tm, nblk)) != 0)
		return err;
	if ((err = wait_status(s, NI_CMD_COMPLETE, "command", 0)) != 0)
		return err;
	for (int b = 0; b < nblk; b++) {
		if ((err = wait_status(s, writing ? NI_BUF_WR_READY :
		    NI_BUF_RD_READY, "buffer", 0)) != 0)
			return err;
		for (int w = 0; w < 128; w++) {
			if (writing)
				wr4(s, SDHC_DATA, *p++);
			else
				*p++ = rd4(s, SDHC_DATA);
		}
	}
	return wait_status(s, NI_XFER_COMPLETE, "transfer", 0);
}

static int
rw_cmd(int writing, int n)
{
	if (writing)
		return n == 1 ? MMC_WRITE_SINGLE : MMC_WRITE_MULTIPLE;
	return n == 1 ? MMC_READ_SINGLE : MMC_READ_MULTIPLE;
}

/* n <= PIO_BLKS blocks by PIO; on error the card is recovered. */
static int
rw_pio(struct sdhc *s, int writing, uint32_t sec, void *data, int n)
{
	int err = pio_cmd(s, rw_cmd(writing, n), sec, data, n, writing);

	if (err)
		recover(s);
	s->st.pio_cmds[writing]++;
	s->st.pio_bytes[writing] += (uint64_t)n * 512;
	return err;
}

static int
rw_pio_all(struct sdhc *s, int writing, uint32_t sec, char *data, int nblk)
{
	int err = 0;

	while (nblk > 0 && err == 0) {
		int n = MIN(nblk, PIO_BLKS);
		err = rw_pio(s, writing, sec, data, n);
		sec += n;
		data += n * 512;
		nblk -= n;
	}
	return err;
}

/* ---- ADMA2 ---- */

static void
desc_put(struct sdhc *s, int i, uint16_t attr, uint32_t len, uint64_t pa)
{
	uint8_t *d = s->desc + i * s->desc_sz;

	memset(d, 0, s->desc_sz);
	*(volatile uint16_t *)(d + 0) = attr;
	*(volatile uint16_t *)(d + 2) = (uint16_t)len;
	*(volatile uint32_t *)(d + 4) = (uint32_t)pa;
	if (s->desc_sz >= 12)
		*(volatile uint32_t *)(d + 8) = (uint32_t)(pa >> 32);
}

static void
dma_diag(struct sdhc *s)
{
	printf("%s: adma err %#x addr %#x:%08x eint %#x acmd12 %#x ps %#x\n",
	    s->name, rd1(s, SDHC_ADMA_ERR), rd4(s, SDHC_ADMA_ADDR_HI),
	    rd4(s, SDHC_ADMA_ADDR_LO), rd2(s, SDHC_EINTR_STATUS),
	    rd2(s, SDHC_ACMD12_ERR), rd4(s, SDHC_PRESENT_STATE));
	if (s->diag)
		s->diag(s);
}

/*
 * One data command by ADMA2 between the card and the bounce buffer
 * region [off, off + nblk * 512).  No card recovery here: callers decide.
 */
static int
dma_cmd(struct sdhc *s, int cmd, uint32_t arg, size_t off, int nblk,
    int writing)
{
	size_t len = (size_t)nblk * 512;
	uint8_t *va = s->bounce + off;
	uint64_t pa = s->bounce_pa + off;
	uint16_t tm = TM_DMA_EN | (writing ? 0 : TM_READ);
	uint8_t hc;
	int nd = 0, err;

	if (off + len > BOUNCE_SIZE || nblk == 0)
		return EINVAL;
	for (size_t o = 0; o < len; o += SEG_MAX) {
		size_t l = MIN(SEG_MAX, len - o);
		uint16_t attr = ADMA2_VALID | ADMA2_TRAN;
		if (o + l == len)
			attr |= ADMA2_END;
		desc_put(s, nd++, attr, l, pa + o);
	}
	desc_put(s, nd, 0, 0, 0);		/* never reached: END above */
	if (s->inject) {
		/* test hook: an invalid first descriptor is an ADMA error */
		s->inject = 0;
		desc_put(s, 0, ADMA2_TRAN, SEG_MAX, pa);
		printf("%s: injecting a DMA error\n", s->name);
	}
	/* descriptors and outgoing data to memory; no dirty lines left over
	 * the incoming buffer that could be evicted onto DMA'd data */
	dcache_wb_poc((vaddr_t)s->desc, (nd + 1) * s->desc_sz);
	if (writing)
		dcache_wb_poc((vaddr_t)va, len);
	else
		dcache_wbinv_poc((vaddr_t)va, len);

	hc = rd1(s, SDHC_HOST_CTL) & ~HC_DMA_MASK;
	wr1(s, SDHC_HOST_CTL, hc | (s->dma64 && !s->v4 ? HC_DMA_ADMA64 :
	    HC_DMA_ADMA32));
	wr4(s, SDHC_ADMA_ADDR_LO, (uint32_t)s->desc_pa);
	if (s->dma64)
		wr4(s, SDHC_ADMA_ADDR_HI, (uint32_t)((uint64_t)s->desc_pa >> 32));

	if (nblk > 1)
		tm |= TM_MULTI | TM_BLK_CNT_EN | TM_AUTO_CMD12;
	err = issue(s, cmd, arg, CMD_DATA | CMD_CRC | CMD_INDEX | CMD_RESP_48,
	    tm, nblk);
	if (err == 0)
		err = wait_status(s, NI_CMD_COMPLETE, "dma command", 0);
	if (err == 0)
		err = wait_status(s, NI_XFER_COMPLETE, "dma transfer", 0);
	if (err)
		dma_diag(s);

	/* back to "SDMA" selection: some hosts do PIO badly with ADMA set */
	wr1(s, SDHC_HOST_CTL, rd1(s, SDHC_HOST_CTL) & ~HC_DMA_MASK);
	/* drop lines the CPU may have speculatively fetched meanwhile */
	if (!writing)
		dcache_inv_poc((vaddr_t)va, len);
	s->st.dma_cmds[writing]++;
	if (err == 0)
		s->st.dma_bytes[writing] += len;
	return err;
}

static void
dma_off(struct sdhc *s, const char *why, int dead)
{
	if (s->dma)
		printf("%s: DMA off (%s), using PIO\n", s->name, why);
	s->dma = 0;
	s->dma_dead |= dead;
	strlcpy(s->reason, why, sizeof(s->reason));
}

/* n <= DMA_BLKS blocks by DMA, with PIO retry and write verification. */
static int
rw_dma(struct sdhc *s, int writing, uint32_t sec, char *data, int n)
{
	size_t len = (size_t)n * 512;
	int err;

	if (writing)
		memcpy(s->bounce, data, len);
	err = dma_cmd(s, rw_cmd(writing, n), sec, 0, n, writing);
	if (err == 0 && s->iommu_fault && s->iommu_fault(s, 1)) {
		printf("%s: IOMMU fault during DMA\n", s->name);
		err = EIO;
	}
	if (err) {
		s->st.dma_errors++;
		printf("%s: DMA %s of %d blocks at %u failed (%d), "
		    "retrying by PIO\n", s->name, writing ? "write" : "read",
		    n, sec, err);
		recover(s);
		dma_off(s, "runtime DMA error", 1);
		return rw_pio_all(s, writing, sec, data, n);
	}
	if (!writing) {
		memcpy(data, s->bounce, len);
		return 0;
	}
	if (s->verify_left == 0)
		return 0;
	if (s->verify_left > 0 && --s->verify_left == 0)
		printf("%s: first %d DMA writes verified\n", s->name,
		    VERIFY_WRITES);
	err = rw_pio_all(s, 0, sec, (char *)s->bounce, n);
	if (err == 0 && memcmp(s->bounce, data, len) == 0) {
		s->st.verified++;
		return 0;
	}
	s->st.dma_errors++;
	printf("%s: DMA write of %d blocks at %u %s; rewriting by PIO\n",
	    s->name, n, sec, err ? "could not be read back" : "read back wrong");
	dma_off(s, "DMA write verify failed", 1);
	if ((err = rw_pio_all(s, 1, sec, data, n)) != 0)
		return err;
	if ((err = rw_pio_all(s, 0, sec, (char *)s->bounce, n)) != 0)
		return err;
	if (memcmp(s->bounce, data, len) != 0) {
		printf("%s: PIO rewrite at %u reads back wrong too\n", s->name,
		    sec);
		return EIO;
	}
	return 0;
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
		int n;
		if (s->dma) {
			n = MIN(nblk, DMA_BLKS);
			err = rw_dma(s, writing, sec, data, n);
		} else {
			n = MIN(nblk, PIO_BLKS);
			err = rw_pio(s, writing, sec, data, n);
		}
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

/* Capabilities, descriptor format, bounce buffer.  0: DMA possible. */
static int
dma_init(struct sdhc *s)
{
	uint32_t caps = rd4(s, SDHC_CAPABILITIES);
	int ver = rd2(s, SDHC_HOST_VERSION) & 0xff;
	uint16_t hc2 = ver >= 2 ? rd2(s, SDHC_HOST_CTL2) : 0;
	paddr_t pa;

	if (ver < 1 || !(caps & CAP_ADMA2)) {
		snprintf(s->reason, sizeof(s->reason), "no ADMA2 (version %d, "
		    "caps %#x)", ver + 1, caps);
		return -1;
	}
	/*
	 * Host control 2 is left as firmware set it (writes to it can
	 * start signal-voltage switching on this host).  Without v4 mode a
	 * 64-bit ADMA2 descriptor is 12 bytes (what sdhci-msm uses until
	 * CQE is on); in v4 mode it is 16 and 64-bit addressing is a
	 * host control 2 bit.
	 */
	s->v4 = ver >= 3 && (hc2 & HC2_V4);
	if (s->v4) {
		s->dma64 = (hc2 & HC2_64BIT_ADDR) != 0;
		s->desc_sz = s->dma64 ? 16 : 8;
	} else {
		s->dma64 = (caps & CAP_64BIT) != 0;
		s->desc_sz = s->dma64 ? 12 : 8;
	}
	if ((pa = uvm_page_alloc_pa(UVM_ZERO)) == 0) {
		strlcpy(s->reason, "no memory", sizeof(s->reason));
		return -1;
	}
	s->desc_pa = pa;
	s->desc = (uint8_t *)PHYS_TO_DMAP(pa);
	if ((pa = uvm_pages_alloc(BOUNCE_ORDER, UVM_ZERO)) == 0) {
		uvm_page_free_pa(s->desc_pa);
		s->desc = NULL;
		strlcpy(s->reason, "no memory", sizeof(s->reason));
		return -1;
	}
	s->bounce_pa = pa;
	s->bounce = (uint8_t *)PHYS_TO_DMAP(pa);
	if (!s->dma64 && (s->bounce_pa + BOUNCE_SIZE > (1ULL << 32) ||
	    s->desc_pa + PAGE_SIZE > (1ULL << 32))) {
		strlcpy(s->reason, "32-bit DMA, buffers above 4 GiB",
		    sizeof(s->reason));
		return -1;
	}
	printf("%s: SDHCI %d.00, ADMA2 %d-bit, %d-byte descriptors%s, "
	    "bounce %#llx\n", s->name, ver + 1, s->dma64 ? 64 : 32,
	    s->desc_sz, s->v4 ? " (v4 mode)" : "",
	    (unsigned long long)s->bounce_pa);
	return 0;
}

/*
 * One self-check step: DMA-read nblk blocks at sec into the bounce
 * buffer at off, twice with different fill patterns, and compare with
 * the PIO copy in ref; the bounce bytes outside the window must keep
 * the fill (no overrun, no wrong address inside the buffer).
 */
static int
check_one(struct sdhc *s, uint32_t sec, const uint8_t *ref, size_t off,
    int nblk)
{
	static const uint8_t fills[2] = { 0xa5, 0x5a };
	size_t len = (size_t)nblk * 512;

	for (int f = 0; f < 2; f++) {
		memset(s->bounce, fills[f], BOUNCE_SIZE);
		int err = dma_cmd(s, rw_cmd(0, nblk), sec, off, nblk, 0);
		if (err) {
			recover(s);
			snprintf(s->reason, sizeof(s->reason),
			    "self-check: DMA read error %d", err);
			return -1;
		}
		if (s->iommu_fault && s->iommu_fault(s, 1)) {
			strlcpy(s->reason, "self-check: IOMMU fault",
			    sizeof(s->reason));
			return -1;
		}
		/* dma_cmd invalidated only the window; the guards too */
		dcache_inv_poc((vaddr_t)s->bounce, BOUNCE_SIZE);
		if (memcmp(s->bounce + off, ref, len) != 0) {
			size_t i = 0;
			while (i < len && s->bounce[off + i] == ref[i])
				i++;
			snprintf(s->reason, sizeof(s->reason),
			    "self-check: data differs at block %u+%zu",
			    sec, i);
			printf("%s: self-check at block %u+%zu bytes: pio ",
			    s->name, sec, i);
			for (size_t k = 0; k < 4; k++)
				printf("%02x", ref[MIN(i + k, len - 1)]);
			printf(" dma ");
			for (size_t k = 0; k < 4; k++)
				printf("%02x",
				    s->bounce[off + MIN(i + k, len - 1)]);
			printf("\n");
			return -1;
		}
		for (size_t i = 0; i < BOUNCE_SIZE; i++) {
			if (i == off) {
				i += len - 1;
				continue;
			}
			if (s->bounce[i] != fills[f]) {
				snprintf(s->reason, sizeof(s->reason),
				    "self-check: DMA wrote outside its window "
				    "(+%zu)", i);
				return -1;
			}
		}
	}
	return 0;
}

static int
dma_selfcheck(struct sdhc *s, uint64_t nsecs)
{
	/* window offsets: page-offset (guards on both sides) and 0 */
	struct { uint32_t sec; size_t off; int nblk; } steps[8];
	int ns = 0, rv = 0;
	uint8_t *ref;

	if (nsecs < 4 * DMA_BLKS) {
		strlcpy(s->reason, "self-check: disk too small",
		    sizeof(s->reason));
		return -1;
	}
	steps[ns++] = (typeof(steps[0])){ 0, PAGE_SIZE, CHK_BLKS };
	steps[ns++] = (typeof(steps[0])){ 0, PAGE_SIZE + 512, 1 };
	steps[ns++] = (typeof(steps[0])){ 0, 0, DMA_BLKS };
	steps[ns++] = (typeof(steps[0])){ (uint32_t)(nsecs / 2), PAGE_SIZE,
	    CHK_BLKS };
	steps[ns++] = (typeof(steps[0])){ (uint32_t)(nsecs / 2) + 7,
	    PAGE_SIZE, 3 };
	steps[ns++] = (typeof(steps[0])){ (uint32_t)(nsecs - DMA_BLKS), 0,
	    DMA_BLKS };

	ref = malloc(BOUNCE_SIZE, M_TEMP, M_WAITOK);
	for (int i = 0; i < ns && rv == 0; i++) {
		if (rw_pio_all(s, 0, steps[i].sec, (char *)ref,
		    steps[i].nblk) != 0) {
			strlcpy(s->reason, "self-check: PIO read error",
			    sizeof(s->reason));
			rv = -1;
			break;
		}
		if (s->opt_failcheck && i == ns - 1)
			ref[100] ^= 1;	/* test hook: emmc=failcheck */
		rv = check_one(s, steps[i].sec, ref, steps[i].off,
		    steps[i].nblk);
	}
	free(ref, M_TEMP, BOUNCE_SIZE);
	return rv;
}

static int
sdhc_ioctl(struct disk *dk, u_long cmd, void *data, int fflag,
    struct proc *p)
{
	struct sdhc *s = dk->dk_softc;
	int err;

	switch (cmd) {
	case SDHCIOCGSTAT: {
		struct sdhc_dmastat *st = data;
		*st = s->st;
		st->mode = s->dma ? SDHC_MODE_DMA : SDHC_MODE_PIO;
		st->dma_ok = s->dma_ok;
		st->dma_dead = s->dma_dead;
		st->dma_bits = s->dma_ok ? (s->dma64 ? 64 : 32) : 0;
		st->desc_size = s->dma_ok ? s->desc_sz : 0;
		st->verify_left = s->verify_left;
		strlcpy(st->reason, s->dma ? "" : s->reason,
		    sizeof(st->reason));
		return 0;
	}
	case SDHCIOCSMODE:
		if ((err = suser(p)) != 0)
			return err;
		if (*(int *)data == SDHC_MODE_PIO) {
			s->dma = 0;
			strlcpy(s->reason, "set by ioctl", sizeof(s->reason));
			return 0;
		}
		if (*(int *)data != SDHC_MODE_DMA)
			return EINVAL;
		if (!s->dma_ok || s->dma_dead)
			return EPERM;
		s->dma = 1;
		return 0;
	case SDHCIOCINJECT:
		if ((err = suser(p)) != 0)
			return err;
		if (!s->dma)
			return ENXIO;
		s->inject = 1;
		return 0;
	}
	return ENOTTY;
}

/* ---- boot-time timing-mode switch (emmc=hs200,ddr52,hs) ---- */

/* EXT_CSD write: CMD6 access 3 (write byte), set 1 (normal). */
static int
extcsd_wr(struct sdhc *s, uint8_t index, uint8_t value)
{
	return sdhc_cmd(s, MMC_SWITCH,
	    (3u << 24) | ((uint32_t)index << 16) | ((uint32_t)value << 8) | 1,
	    CMD_RESP_48_BUSY | CMD_CRC | CMD_INDEX, NULL);
}

/*
 * Firmware left the card in transfer state but possibly in a slow
 * timing mode and with a conservative clock.  emmc=hs200/ ddr52/hs
 * tries to move to the faster mode, following the Linux mmc core
 * sequence: CMD6 for the card side, host control bits and the MSM
 * PHY (DLL/DDR) config, then the SDCC apps clock.  The result is
 * verified by re-reading EXT_CSD (CRC-protected); on any mismatch or
 * command error everything is put back and the old mode kept.
 */
static void
try_timing(struct sdhc *s, uint8_t *ext0)
{
	static const char *const names[] = { "legacy", "hs", "ddr52",
	    "hs200" };
	static const uint32_t wants[] = { 0, 52000000, 104000000,
	    200000000 };
	static const uint16_t uhs[] = { 0, 0, HC2_UHS_DDR50,
	    HC2_UHS_SDR104 };
	uint8_t ext2[512];
	uint32_t old_dll = 0, old_ddr = 0, old_vs = 0;
	uint8_t hc1 = rd1(s, SDHC_HOST_CTL);
	uint16_t hc2 = rd2(s, SDHC_HOST_CTL2);
	int mode = s->opt_mode, changed = 0, err = 0, ndiff = 0, i;

	/* card must advertise the mode (EXT_CSD CARD_TYPE, byte 196) */
	if (mode == 3 && !(ext0[196] & 0x30)) {
		printf("%s: card has no HS200 (card_type %#x)\n", s->name,
		    ext0[196]);
		return;
	}
	if (mode == 2 && !(ext0[196] & 0x0c)) {
		printf("%s: card has no DDR52 (card_type %#x)\n", s->name,
		    ext0[196]);
		return;
	}

	printf("%s: trying timing mode %s (was hs_timing %u bw %u)\n",
	    s->name, names[mode], ext0[185], ext0[183]);

	/* card side, still at the old clock */
	if (mode == 3) {
		if (ext0[183] != 2 &&		/* 8-bit SDR */
		    (err = extcsd_wr(s, 183, 2)) != 0)
			goto out;
		changed |= 1;
		if ((err = extcsd_wr(s, 185, 2)) != 0)	/* HS200 */
			goto out;
		changed |= 2;
	} else if (mode == 2) {
		if (ext0[185] < 1 &&		/* DDR52 needs HS first */
		    (err = extcsd_wr(s, 185, 1)) != 0)
			goto out;
		changed |= 2;
		if (ext0[183] != 6 &&		/* 8-bit DDR */
		    (err = extcsd_wr(s, 183, 6)) != 0)
			goto out;
		changed |= 1;
	} else {
		if ((err = extcsd_wr(s, 185, 1)) != 0)	/* HS */
			goto out;
		changed |= 2;
	}

	/* host side: 8-bit bus, high-speed, UHS encoding for the mode */
	wr1(s, SDHC_HOST_CTL, (hc1 & ~(HC_BUS_WIDTH_MASK | HC_HISPD)) |
	    2 | HC_HISPD);
	wr2(s, SDHC_HOST_CTL2, (hc2 & ~HC2_UHS_MASK) | uhs[mode]);

	/* MSM PHY: DLL/DDR config from DT, clocks kept on during xfer */
	if (s->dll_cfg || s->ddr_cfg) {
		old_dll = rd4(s, s->base + MSM_CORE_DLL_CONFIG);
		old_ddr = rd4(s, s->base + MSM_CORE_DDR_CONFIG);
		old_vs = rd4(s, s->base + MSM_CORE_VENDOR_SPEC);
		if (s->dll_cfg)
			wr4(s, s->base + MSM_CORE_DLL_CONFIG, s->dll_cfg);
		if (s->ddr_cfg)
			wr4(s, s->base + MSM_CORE_DDR_CONFIG, s->ddr_cfg);
		wr4(s, s->base + MSM_CORE_VENDOR_SPEC,
		    old_vs & ~MSM_CLK_PWRSAVE);
		if (mode == 3) {
			/* DLL on for >100 MHz core (HS200), per sdhci-msm */
			uint32_t d = rd4(s, s->base + MSM_CORE_DLL_CONFIG);
			d |= MSM_DLL_RST;
			wr4(s, s->base + MSM_CORE_DLL_CONFIG, d);
			d |= MSM_DLL_PDN;
			wr4(s, s->base + MSM_CORE_DLL_CONFIG, d);
			d &= ~MSM_DLL_RST;
			wr4(s, s->base + MSM_CORE_DLL_CONFIG, d);
			d &= ~MSM_DLL_PDN;
			wr4(s, s->base + MSM_CORE_DLL_CONFIG, d);
			d |= MSM_DLL_EN;
			wr4(s, s->base + MSM_CORE_DLL_CONFIG, d);
		}
	}

	/* SDCLK: MSM ignores the SDHCI divider; rate comes from GCC */
	if (s->sdcc && wants[mode]) {
		uint32_t got = qcgcc_sdcc_rate(s->sdcc, wants[mode]);
		printf("%s: sdcc%d clock -> %uHz (want %uHz)\n", s->name,
		    s->sdcc, got, wants[mode]);
	}

	/* verify: EXT_CSD again, everything but width/timing must match */
	memset(ext2, 0, sizeof(ext2));
	if ((err = pio_cmd(s, MMC_SEND_EXT_CSD, 0, ext2, 1, 0)) != 0) {
		printf("%s: EXT_CSD re-read failed (%d)\n", s->name, err);
		recover(s);
		goto out;
	}
	for (i = 0; i < 512; i++) {
		if (i == 183 || i == 185)
			continue;
		if (ext2[i] != ext0[i]) {
			if (!ndiff)
				printf("%s: extcsd[%d] %#x != %#x\n", s->name,
				    i, ext2[i], ext0[i]);
			ndiff++;
		}
	}
	if (ndiff) {
		printf("%s: %d EXT_CSD bytes differ, reverting\n",
		    s->name, ndiff);
		err = EIO;
		goto out;
	}
	printf("%s: timing mode %s active (hs_timing %u bw %u)\n",
	    s->name, names[mode], ext2[185], ext2[183]);
	return;

out:
	if (err == 0)
		err = EIO;
	/* undo in reverse order: clock, host regs, card */
	if (s->sdcc)
		qcgcc_sdcc_restore(s->sdcc);
	if (s->dll_cfg || s->ddr_cfg) {
		wr4(s, s->base + MSM_CORE_DLL_CONFIG, old_dll);
		wr4(s, s->base + MSM_CORE_DDR_CONFIG, old_ddr);
		wr4(s, s->base + MSM_CORE_VENDOR_SPEC, old_vs);
	}
	wr2(s, SDHC_HOST_CTL2, hc2);
	wr1(s, SDHC_HOST_CTL, hc1);
	if (changed & 2)
		extcsd_wr(s, 185, ext0[185]);
	if (changed & 1)
		extcsd_wr(s, 183, ext0[183]);
	printf("%s: timing switch failed (%d), old mode restored\n",
	    s->name, err);
}

/*
 * Common attach: polling setup, EXT_CSD capacity (PIO), DMA bring-up
 * and self-check, disk.  The front end has set base, name, the options
 * and its IOMMU hooks; a non-empty s->reason on entry means the front
 * end found DMA unsafe (e.g. SMMU state unknown): PIO only.
 */
int
sdhc_attach_common(struct sdhc *s)
{
	uint8_t *ext;
	uint32_t secs;

	/* report status by polling; no interrupt signals */
	wr2(s, SDHC_NINTR_SIGNAL_EN, 0);
	wr2(s, SDHC_EINTR_SIGNAL_EN, 0);
	wr2(s, SDHC_NINTR_STATUS_EN, 0xffff);
	wr2(s, SDHC_EINTR_STATUS_EN, 0xffff);
	wr2(s, SDHC_NINTR_STATUS, 0xffff);
	wr2(s, SDHC_EINTR_STATUS, 0xffff);

	/* EXT_CSD: capacity (SEC_COUNT) of the user area */
	ext = malloc(512, M_TEMP, M_WAITOK | M_ZERO);
	if (pio_cmd(s, MMC_SEND_EXT_CSD, 0, ext, 1, 0) != 0) {
		printf("%s: eMMC not responding (state left by firmware?)\n",
		    s->name);
		free(ext, M_TEMP, 512);
		return -1;
	}
	secs = ext[212] | ext[213] << 8 | ext[214] << 16 |
	    (uint32_t)ext[215] << 24;
	printf("%s: eMMC, rev %d, %u MiB, %s\n", s->name, ext[192],
	    secs / 2048, s->writable ? "read-write" :
	    "read-only (emmc=rw to allow writes)");

	{
		uint32_t caps = rd4(s, SDHC_CAPABILITIES);
		uint32_t cc = rd4(s, SDHC_CLOCK_CTL);
		uint32_t hc = rd4(s, SDHC_HOST_CTL);
		uint16_t hc2 = rd2(s, SDHC_HOST_CTL2);
		uint32_t base = (caps >> 8) & 0xff;	/* MHz */
		uint32_t div = (cc >> 8) & 0xff;
		printf("%s: caps %#x clock_ctl %#x base %uMHz/%uMHz "
		    "div %u -> %uMHz\n", s->name, caps, cc,
		    base * 2, base, div, div ? base * 1000 / (2 * div) : 0);
		printf("%s: host_ctl %#x (bw %u dma %u hispd %u) hc2 %#x "
		    "ver %u\n", s->name, hc, hc & 3, (hc >> 3) & 3,
		    (hc >> 2) & 1, hc2, rd2(s, SDHC_HOST_VERSION) & 0xff);
		printf("%s: extcsd 168-219:", s->name);
		for (int i = 168; i <= 219; i++)
			printf(" %02x", ext[i]);
		printf("\n%s: extcsd 33:%02x 51:%02x 62-64:%02x %02x %02x "
		    "165:%02x 226:%02x 255:%02x\n", s->name, ext[33],
		    ext[51], ext[62], ext[63], ext[64], ext[165], ext[226],
		    ext[255]);
	}
	if (s->opt_mode)
		try_timing(s, ext);
	free(ext, M_TEMP, 512);

	if (s->opt_pio)
		strlcpy(s->reason, "emmc=pio", sizeof(s->reason));
	else if (s->reason[0] == 0 && dma_init(s) == 0 &&
	    dma_selfcheck(s, secs) == 0) {
		s->dma_ok = s->dma = 1;
		s->verify_left = s->opt_verify ? -1 : VERIFY_WRITES;
	}
	if (s->dma)
		printf("%s: DMA self-check passed, using ADMA2 (first %s DMA "
		    "writes read back)\n", s->name, s->opt_verify ? "all" :
		    "64");
	else
		printf("%s: PIO (%s)\n", s->name, s->reason);

	strlcpy(s->dk.dk_name, "sd", sizeof(s->dk.dk_name));
	s->dk.dk_secsize = 512;
	s->dk.dk_nsecs = secs;
	s->dk.dk_strategy = sdhc_strategy;
	s->dk.dk_ioctl = sdhc_ioctl;
	s->dk.dk_softc = s;
	s->dk.dk_readonly = !s->writable;
	disk_attach(&s->dk);
	return 0;
}
