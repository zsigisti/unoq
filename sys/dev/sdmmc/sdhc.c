/*
 * SDHCI eMMC core: PIO and ADMA2 transfers on a card that firmware (or
 * a front end) has already brought to transfer state with 512-byte
 * blocks.  Short waits poll; long ones (a DMA transfer, a busy card)
 * sleep until the controller interrupts, or poll while yielding the CPU when the front end has no interrupt.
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
#include <dev/sdmmc/sdhcreg.h>
#include <dev/sdmmc/sdhcvar.h>
#include <machine/intr.h>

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
	s->opt_nocache = opt_has(m, "nocache");
	s->opt_nocq = opt_has(m, "nocq");
	s->opt_failcheck = opt_has(m, "failcheck");
	/* bus speed: best the card and host manage (default), or a cap */
	s->opt_speed = opt_has(m, "keep") ? SPEED_KEEP :
	    opt_has(m, "ddr52") ? SPEED_DDR52 :
	    opt_has(m, "hs200") ? SPEED_HS200 : SPEED_HS400;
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
 * Sleep until the controller signals NINTR `bits' or an error, or one
 * clock tick passes (a lost interrupt costs a tick, never the request).
 * Only the interrupt handler and this function touch the signal
 * enables, both under imtx; the status is acked by the waiter.
 */
static void
sdhc_sleep(struct sdhc *s, uint16_t bits)
{
	mtx_enter(&s->imtx);
	if (!(rd2(s, SDHC_NINTR_STATUS) & (bits | NI_ERROR))) {
		wr2(s, SDHC_EINTR_SIGNAL_EN, 0xffff);
		wr2(s, SDHC_NINTR_SIGNAL_EN, bits);
		s->nsleep++;
		msleep(&s->imtx, &s->imtx, 0, "sdhcio", 1);
		wr2(s, SDHC_NINTR_SIGNAL_EN, 0);
		wr2(s, SDHC_EINTR_SIGNAL_EN, 0);
	}
	mtx_leave(&s->imtx);
}

static int
sdhc_intr(void *arg, struct trapframe *tf)
{
	struct sdhc *s = arg;

	mtx_enter(&s->imtx);
	if (sdhc_cq_intr(s)) {
		s->nintr++;
		mtx_leave(&s->imtx);
		return 1;
	}
	/* level-triggered: mask the line; the waiter reads and acks */
	wr2(s, SDHC_NINTR_SIGNAL_EN, 0);
	wr2(s, SDHC_EINTR_SIGNAL_EN, 0);
	s->nintr++;
	wakeup(&s->imtx);
	mtx_leave(&s->imtx);
	return 1;
}

static void
sdhc_intr_establish(struct sdhc *s, int node)
{
	int type = IST_LEVEL, irq = fdt_intr_decode(node, 0, &type);

	if (irq < 0 || intr_establish(irq, type, sdhc_intr, s, s->name) ==
	    NULL) {
		printf("%s: no interrupt, waits poll\n", s->name);
		return;
	}
	s->irq = 1;
}

/* One step of a long wait: sleep, yield, or (cold) spin a microsecond. */
static void
wait_step(struct sdhc *s, uint16_t bits, int i)
{
	if (s->sleepok && s->irq)
		sdhc_sleep(s, bits);
	else {
		delay(1);
		if (s->sleepok && (i & 31) == 0)
			yield();
	}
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
	uint64_t end = nsecuptime() + 2000000000ULL;

	for (int i = 0;; i++) {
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
		if (i < 200)		/* commands finish in microseconds */
			continue;
		if ((i & 15) == 0 && nsecuptime() > end)
			break;
		if (i == 200)
			s->nslow++;
		wait_step(s, bits, i);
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
issue_bs(struct sdhc *s, int cmd, uint32_t arg, uint16_t cflags, uint16_t tm,
    int nblk, int bsz)
{
	int err;

	if ((err = wait_idle(s)) != 0)
		return err;
	wr2(s, SDHC_NINTR_STATUS, 0xffff);
	wr2(s, SDHC_EINTR_STATUS, 0xffff);
	if (nblk) {
		wr2(s, SDHC_BLOCK_SIZE, bsz);
		wr2(s, SDHC_BLOCK_COUNT, nblk);
	}
	wr4(s, SDHC_ARGUMENT, arg);
	wr2(s, SDHC_TRANSFER_MODE, tm);
	wr2(s, SDHC_COMMAND, (cmd << 8) | cflags);
	return 0;
}

static int
issue(struct sdhc *s, int cmd, uint32_t arg, uint16_t cflags, uint16_t tm,
    int nblk)
{
	return issue_bs(s, cmd, arg, cflags, tm, nblk, 512);
}

/*
 * One block of `len' bytes (a multiple of 4, at most 512) read by PIO,
 * errors not reported: bus-speed setup (EXT_CSD, the CMD21 tuning
 * block), where failing is expected and handled by the caller.
 */
int
sdhc_read_block(struct sdhc *s, int cmd, uint32_t arg, void *buf, int len)
{
	uint32_t *p = buf;
	int err;

	if ((err = issue_bs(s, cmd, arg, CMD_DATA | CMD_CRC | CMD_INDEX |
	    CMD_RESP_48, TM_READ, 1, len)) != 0)
		return err;
	if ((err = wait_status(s, NI_CMD_COMPLETE, "command", 1)) != 0 ||
	    (err = wait_status(s, NI_BUF_RD_READY, "buffer", 1)) != 0)
		return err;
	for (int w = 0; w < len / 4; w++)
		*p++ = rd4(s, SDHC_DATA);
	return wait_status(s, NI_XFER_COMPLETE, "transfer", 1);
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
void
sdhc_recover(struct sdhc *s)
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
	int err;

	s->unflushed |= writing;
	err = pio_cmd(s, rw_cmd(writing, n), sec, data, n, writing);

	if (err)
		sdhc_recover(s);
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

struct seg {
	uint8_t		*va;		/* in the direct map */
	size_t		 len;
};

/*
 * One data command by ADMA2 between the card and the n pieces of memory
 * in sg, each in whole cache lines.  No card recovery here: callers decide.
 */
static int
dma_segs(struct sdhc *s, int cmd, uint32_t arg, const struct seg *sg, int n,
    int writing)
{
	size_t len = 0;
	uint16_t tm = TM_DMA_EN | (writing ? 0 : TM_READ);
	uint8_t hc;
	int nd = 0, err, nblk;

	for (int i = 0; i < n; i++)
		len += sg[i].len;
	nblk = len / 512;
	if (nblk == 0 || (len / SEG_MAX + n + 1) * s->desc_sz > PAGE_SIZE)
		return EINVAL;
	s->unflushed |= writing;
	for (int i = 0; i < n; i++)
		for (size_t o = 0; o < sg[i].len; o += SEG_MAX) {
			size_t l = MIN(SEG_MAX, sg[i].len - o);
			uint16_t attr = ADMA2_VALID | ADMA2_TRAN;
			if (i == n - 1 && o + l == sg[i].len)
				attr |= ADMA2_END;
			desc_put(s, nd++, attr, l, DMAP_TO_PHYS(sg[i].va) + o);
		}
	desc_put(s, nd, 0, 0, 0);		/* never reached: END above */
	if (s->inject == 1) {
		/* test hook: an invalid first descriptor is an ADMA error */
		s->inject = 0;
		desc_put(s, 0, ADMA2_TRAN, SEG_MAX, DMAP_TO_PHYS(sg[0].va));
		printf("%s: injecting a DMA error\n", s->name);
	}
	/* descriptors and outgoing data to memory; no dirty lines left over
	 * the incoming buffer that could be evicted onto DMA'd data */
	dcache_wb_poc((vaddr_t)s->desc, (nd + 1) * s->desc_sz);
	for (int i = 0; i < n; i++) {
		if (writing)
			dcache_wb_poc((vaddr_t)sg[i].va, sg[i].len);
		else
			dcache_wbinv_poc((vaddr_t)sg[i].va, sg[i].len);
	}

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
	for (int i = 0; i < n && !writing; i++)
		dcache_inv_poc((vaddr_t)sg[i].va, sg[i].len);
	s->st.dma_cmds[writing]++;
	if (err == 0)
		s->st.dma_bytes[writing] += len;
	return err;
}

/* The same with nblk blocks at off in the bounce buffer. */
static int
dma_cmd(struct sdhc *s, int cmd, uint32_t arg, size_t off, int nblk,
    int writing)
{
	struct seg sg = { s->bounce + off, (size_t)nblk * 512 };

	if (off + sg.len > BOUNCE_SIZE)
		return EINVAL;
	return dma_segs(s, cmd, arg, &sg, 1, writing);
}

/*
 * Can the card reach bp's data itself?  The stream sees physical memory
 * (see sdhc_msm.c).  A partly covered cache line could hold somebody
 * else's data, which invalidating would lose.
 */
int
sdhc_dma_direct(struct sdhc *s, struct buf *bp)
{
	vaddr_t va = (vaddr_t)bp->b_data;

	return va >= DMAP_BASE && va - DMAP_BASE < DMAP_SIZE &&
	    va % 64 == 0 && bp->b_bcount % 512 == 0 &&
	    (s->dma64 || DMAP_TO_PHYS(va) + bp->b_bcount <= 1ULL << 32);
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
		sdhc_recover(s);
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

	s->sleepok = disk_io_can_sleep();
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
	s->sleepok = 0;
	if (err) {
		bp->b_error = err;
		BUF_SET(bp, B_ERROR);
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
			sdhc_recover(s);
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

/*
 * An ordinary DMA read, for the command queue's self-test.  Once its queue
 * was on, this host may want 16-byte descriptors (sdhci-msm.c says so).
 */
int
sdhc_check_read(struct sdhc *s, uint32_t sec, void *to, int nblk)
{
	int err = dma_cmd(s, rw_cmd(0, nblk), sec, 0, nblk, 0);

	if (err && s->desc_sz == 12) {
		sdhc_recover(s);
		s->desc_sz = 16;
		if ((err = dma_cmd(s, rw_cmd(0, nblk), sec, 0, nblk, 0)) == 0)
			printf("%s: 16-byte descriptors from now on\n",
			    s->name);
	}
	if (err) {
		sdhc_recover(s);
		return err;
	}
	memcpy(to, s->bounce, (size_t)nblk * 512);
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
		s->inject = *(int *)data;
		return 0;
	}
	return ENOTTY;
}
/*
 * Adjacent buffers as one command, straight from or to their memory.  Only
 * the plain path is here: without DMA, with writes still being read back,
 * or for a run that does not fit, the buffers go one by one.
 */
static void
sdhc_strategyv(struct disk *dk, struct buf **bufs, int n)
{
	struct sdhc *s = dk->dk_softc;
	int writing = !(bufs[0]->b_flags & B_READ), err;
	uint32_t sec = (uint32_t)bufs[0]->b_rawblkno;
	size_t len = 0;
	struct seg sg[MAXRUNBUFS];

	if (n > MAXRUNBUFS)
		goto single;
	for (int i = 0; i < n; i++) {
		if (!sdhc_dma_direct(s, bufs[i]) ||
		    bufs[i]->b_rawblkno != (daddr_t)(sec + len / 512))
			goto single;
		sg[i].va = bufs[i]->b_data;
		sg[i].len = bufs[i]->b_bcount;
		len += bufs[i]->b_bcount;
	}
	if (writing) {
		/* what did not change at either end stays out */
		size_t off, l;

		buf_dirty(bufs[n - 1], &off, &l);
		len -= sg[n - 1].len - (off + l);
		sg[n - 1].len = off + l;
		buf_dirty(bufs[0], &off, &l);
		sg[0].va += off;
		sg[0].len -= off;
		len -= off;
		sec += off / 512;
	}
	if (!s->dma || len > MAXRUN ||
	    (writing && (!s->writable || s->verify_left != 0)))
		goto single;

	s->sleepok = disk_io_can_sleep();
	err = dma_segs(s, rw_cmd(writing, len / 512), sec, sg, n, writing);
	if (err == 0 && s->iommu_fault && s->iommu_fault(s, 1)) {
		printf("%s: IOMMU fault during DMA\n", s->name);
		err = EIO;
	}
	if (err) {
		s->st.dma_errors++;
		printf("%s: DMA %s of %d blocks at %u failed (%d), "
		    "retrying by PIO\n", s->name, writing ? "write" : "read",
		    (int)(len / 512), sec, err);
		sdhc_recover(s);
		dma_off(s, "runtime DMA error", 1);
		goto single;
	}
	s->sleepok = 0;
	for (int i = 0; i < n; i++) {
		bufs[i]->b_resid = 0;
		biodone(bufs[i]);
	}
	return;
single:
	for (int i = 0; i < n; i++)
		sdhc_strategy(dk, bufs[i]);
}

/* EXT_CSD bytes of the volatile write cache (eMMC 4.5 on) */
#define EXT_FLUSH_CACHE		32
#define EXT_CACHE_CTRL		33
#define EXT_CACHE_SIZE		249	/* 4 bytes, KiB */
#define EXT_CSD_REV		192
#define EXT_SEC_FEATURES	231

/* CMD6 write-byte; busy on DAT0 until done. */
int
sdhc_ext_write(struct sdhc *s, int index, int value)
{
	return sdhc_cmd(s, MMC_SWITCH, (3U << 24) | ((uint32_t)index << 16) |
	    ((uint32_t)value << 8) | 1, CMD_RESP_48_BUSY | CMD_CRC |
	    CMD_INDEX, NULL);
}

/*
 * Let the card cache writes, if it can: it acknowledges them before the
 * flash is programmed.  bflush() (fsync, sync, umount, reboot, the
 * syncer) ends in sdhc_flush(), which is what makes them durable.
 */
static void
cache_on(struct sdhc *s, uint8_t *ext)
{
	uint32_t kb = ext[EXT_CACHE_SIZE] | ext[EXT_CACHE_SIZE + 1] << 8 |
	    ext[EXT_CACHE_SIZE + 2] << 16 |
	    (uint32_t)ext[EXT_CACHE_SIZE + 3] << 24;

	if (ext[192] < 6 || kb == 0 || !s->writable || s->opt_nocache) {
		printf("%s: write cache %u KiB, off\n", s->name, kb);
		return;
	}
	if (sdhc_ext_write(s, EXT_CACHE_CTRL, 1) != 0 ||
	    pio_cmd(s, MMC_SEND_EXT_CSD, 0, ext, 1, 0) != 0 ||
	    (ext[EXT_CACHE_CTRL] & 1) == 0) {
		printf("%s: write cache %u KiB, could not be enabled\n",
		    s->name, kb);
		return;
	}
	s->cache = 1;
	printf("%s: write cache %u KiB, on\n", s->name, kb);
}

static int
sdhc_qmode(struct disk *dk, int on)
{
	struct sdhc *s = dk->dk_softc;
	int err;

	s->sleepok = disk_io_can_sleep();
	err = sdhc_cq_mode(s, on);
	s->sleepok = 0;
	return err;
}

static int
sdhc_flush(struct disk *dk)
{
	struct sdhc *s = dk->dk_softc;
	int err = 0;

	if (!s->cache || !s->unflushed)
		return 0;
	s->sleepok = disk_io_can_sleep();
	for (int i = 0; i < 3; i++) {
		if ((err = sdhc_ext_write(s, EXT_FLUSH_CACHE, 1)) == 0)
			break;
		sdhc_recover(s);		/* waits for the card to be ready */
	}
	s->sleepok = 0;
	if (err)
		printf("%s: cache flush failed (%d)\n", s->name, err);
	else
		s->unflushed = 0;
	return err;
}

/*
 * Sectors nobody needs any more.  In pieces: the card may take its time,
 * and others want it, too.
 */
#define DISCARD_MAX		(64U << 11)	/* 64 MiB */

static int
sdhc_discard(struct disk *dk, uint64_t sec, uint64_t n)
{
	struct sdhc *s = dk->dk_softc;
	const int r1 = CMD_RESP_48 | CMD_CRC | CMD_INDEX;
	int err = 0;

	if (!s->discard || !s->writable)
		return EOPNOTSUPP;
	s->sleepok = disk_io_can_sleep();
	while (n > 0 && err == 0) {
		uint32_t k = (uint32_t)MIN(n, DISCARD_MAX), r[4];

		if ((err = sdhc_cmd(s, MMC_ERASE_START, (uint32_t)sec, r1,
		    r)) == 0 &&
		    (err = sdhc_cmd(s, MMC_ERASE_END, (uint32_t)sec + k - 1,
		    r1, r)) == 0)
			err = sdhc_cmd(s, MMC_ERASE, s->discard,
			    CMD_RESP_48_BUSY | CMD_CRC | CMD_INDEX, r);
		/* wrong order, address or parameter: status bits 31-27, 19 */
		if (err == 0 && (r[0] & 0xf8080000U))
			err = EIO;
		s->unflushed = 1;
		sec += k;
		n -= k;
	}
	if (err) {
		printf("%s: discard failed (%d), not used again\n", s->name,
		    err);
		s->discard = 0;
		sdhc_recover(s);
	}
	s->sleepok = 0;
	return err;
}

/*
 * A panic's log (crash_dump()): PIO and polling only.  A request may have
 * been under way, its owner stopped for good: get the controller and the
 * card back first.
 */
static int
sdhc_dump(struct disk *dk, uint64_t sec, void *data, int n)
{
	struct sdhc *s = dk->dk_softc;

	s->sleepok = 0;
	sdhc_cq_mode(s, 0);
	if (n == 0)
		return s->cache ? sdhc_ext_write(s, EXT_FLUSH_CACHE, 1) : 0;
	sdhc_recover(s);
	return rw_pio_all(s, 1, (uint32_t)sec, data, n);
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

	/* status is read by polling; signals only while a waiter sleeps */
	mtx_init(&s->imtx, IPL_BIO);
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

	printf("%s: bus %s, %d-bit%s, card types %#x\n", s->name,
	    ext[185] == 0 ? "legacy" : ext[185] == 1 ? "high speed" :
	    ext[185] == 2 ? "HS200" : "HS400",
	    ext[183] == 0 ? 1 : (ext[183] & 3) == 1 ? 4 : 8,
	    ext[183] >= 5 ? " DDR" : "", ext[196]);
	if (s->bus_speed && s->opt_speed != SPEED_KEEP)
		s->bus_speed(s, ext);
	cache_on(s, ext);
	/* GB_CL_EN: can erase single sectors */
	if (ext[EXT_CSD_REV] >= 5 && (ext[EXT_SEC_FEATURES] & 0x10))
		s->discard = ext[EXT_CSD_REV] >= 6 ? ERASE_DISCARD :
		    ERASE_TRIM;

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

	if (!s->opt_nocq)
		sdhc_cq_attach(s, ext, secs);
	free(ext, M_TEMP, 512);

	strlcpy(s->dk.dk_name, "sd", sizeof(s->dk.dk_name));
	s->dk.dk_secsize = 512;
	s->dk.dk_nsecs = secs;
	s->dk.dk_strategy = sdhc_strategy;
	s->dk.dk_strategyv = sdhc_strategyv;
	s->dk.dk_flush = sdhc_flush;
	s->dk.dk_discard = sdhc_discard;
	s->dk.dk_ioctl = sdhc_ioctl;
	s->dk.dk_dump = sdhc_dump;
	if (s->cq != NULL) {
		s->dk.dk_qmode = sdhc_qmode;
		s->dk.dk_qread = sdhc_cq_read;
	}
	s->dk.dk_softc = s;
	s->dk.dk_readonly = !s->writable;
	if (s->fdt_node > 0)
		sdhc_intr_establish(s, s->fdt_node);
	disk_attach(&s->dk);
	return 0;
}
