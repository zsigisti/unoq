/*
 * eMMC command queueing (JEDEC eMMC 5.1, CQHCI host registers).  With
 * several reads waiting the card may take them all and work on them at the
 * same time, which is what a flash card is good at: twice the small reads
 * per second.
 *
 * In queue mode the card takes no ordinary data commands, so the disk layer
 * switches it on when several threads keep waiting for each other's reads,
 * and off before anything else (flushes, ioctls): those go the way they
 * always did.  Writes alone don't turn it on, they are no faster that way,
 * but while it is on they join in, or each one would hold up all the reads.
 * They go first: the card lets a plain one wait behind reads for 8 ms.
 *
 * sdhc_cq_attach() tries it out before anything is mounted and compares what
 * it reads, and the first writes are read back.  Any error, then or later,
 * turns it off for good, and the ordinary path does the request again.
 */
#include <sys/systm.h>
#include <sys/malloc.h>
#include <sys/buf.h>
#include <sys/disk.h>
#include <sys/proc.h>
#include <machine/bootinfo.h>
#include <machine/cpufunc.h>
#include <machine/pmap.h>
#include <uvm/uvm_page.h>
#include <dev/sdmmc/sdhcreg.h>
#include <dev/sdmmc/sdhcvar.h>

#define CQ_CFG		0x08
#define  CFG_ENABLE	(1 << 0)
#define  CFG_TASK128	(1 << 8)
#define  CFG_DCMD	(1 << 12)
#define CQ_CTL		0x0c
#define  CTL_HALT	(1 << 0)
#define  CTL_CLEAR	(1 << 8)
#define CQ_IS		0x10
#define  IS_TCC		(1 << 1)	/* a task is complete */
#define  IS_ERR		((1 << 2) | (1 << 4) | (1 << 5))
#define CQ_ISTE		0x14
#define CQ_ISGE		0x18
#define CQ_TDLBA	0x20
#define CQ_TDLBAU	0x24
#define CQ_TDBR		0x28
#define CQ_TCN		0x2c
#define CQ_SSC2		0x44
#define CQ_TERRI	0x54
#define CQ_MSM_CFG1	0xa00
#define  CFG1_NO_RESET	(3 << 13)	/* enabling must not reset the host */

#define D_VALID		(1ULL << 0)
#define D_END		(1ULL << 1)
#define D_INT		(1ULL << 2)
#define D_ACT(n)	((uint64_t)(n) << 3)	/* 4 data, 5 task, 6 link */
#define D_READ		(1ULL << 12)
#define D_PRIO		(1ULL << 13)	/* before those without it */

#define NI_CQE		(1 << 14)
#define EI_CQE		0x02ff

#define EXT_CMDQ_MODE	15
#define EXT_CMDQ_DEPTH	307
#define EXT_CMDQ_SUPP	308
#define MMC_CMDQ_TASK_MGMT 48

#define NSLOT		16
#define SLOTDESC	2048		/* bytes of transfer descriptors each */
#define TASKSIZE	24		/* task (8) and link (16) descriptor */
#define CQSEG		(32 * 1024)
#define CQ_VERIFY	64

struct cqseg {
	uint8_t		*va;		/* in the direct map */
	size_t		 len;
};

struct sdhc_cq {
	vaddr_t		 base;
	uint8_t		*task;		/* a page */
	uint8_t		*xfer;		/* NSLOT * SLOTDESC */
	uint32_t	 rca;
	int		 depth;
	int		 on;
	int		 err;		/* something went wrong: get out */
	uint32_t	 used;		/* slots taken; all under s->imtx */
	uint32_t	 wait;		/* ... whose task is with the card */
	int		 slotwait;
	int		 chan[NSLOT];
	int		 verify;	/* writes still to be read back */
	uint64_t	 nread, nwrite, nenter;
};

#define rd1(s, r)	(*(volatile uint8_t *)((s)->base + (r)))
#define rd2(s, r)	(*(volatile uint16_t *)((s)->base + (r)))
#define wr1(s, r, v)	(*(volatile uint8_t *)((s)->base + (r)) = (v))
#define wr2(s, r, v)	(*(volatile uint16_t *)((s)->base + (r)) = (v))
#define cqr(q, r)	mmio_read32((q)->base + (r))
#define cqw(q, r, v)	mmio_write32((q)->base + (r), (v))

/* Finished tasks; also called by a waiter in case an interrupt got lost. */
static void
cq_poll(struct sdhc *s)
{
	struct sdhc_cq *q = s->cq;
	uint16_t ei = rd2(s, SDHC_EINTR_STATUS) & EI_CQE;
	uint32_t is = cqr(q, CQ_IS), done;

	MUTEX_ASSERT_LOCKED(&s->imtx);
	if (is)
		cqw(q, CQ_IS, is);
	if (ei || (is & IS_ERR)) {
		wr2(s, SDHC_EINTR_STATUS, ei);
		if (!q->err)
			printf("%s: queue error: eint %#x cqis %#x terri %#x\n",
			    s->name, ei, is, cqr(q, CQ_TERRI));
		q->err = 1;
	}
	done = cqr(q, CQ_TCN);
	if (done)
		cqw(q, CQ_TCN, done);
	wr2(s, SDHC_NINTR_STATUS, NI_CQE);
	done = q->err ? q->wait : done & q->wait;
	q->wait &= ~done;
	for (int i = 0; i < NSLOT; i++)
		if (done & (1U << i))
			wakeup(&q->chan[i]);
}

/* From sdhc_intr, imtx held.  Returns 0 if the queue is not in use. */
int
sdhc_cq_intr(struct sdhc *s)
{
	if (s->cq == NULL || !s->cq->on)
		return 0;
	cq_poll(s);
	return 1;
}

/* Turn queue mode on or off; no request of any kind is under way. */
int
sdhc_cq_mode(struct sdhc *s, int on)
{
	struct sdhc_cq *q = s->cq;
	uint8_t hc;
	int err, i;

	if (q == NULL)
		return ENXIO;
	if (on == q->on)
		return 0;
	if (on) {
		if (q->err || (err = sdhc_ext_write(s, EXT_CMDQ_MODE, 1)) != 0)
			return q->err ? ENXIO : err;
		hc = rd1(s, SDHC_HOST_CTL) & ~HC_DMA_MASK;
		wr1(s, SDHC_HOST_CTL, hc | HC_DMA_ADMA64);
		wr2(s, SDHC_BLOCK_SIZE, (7 << 12) | 512);
		wr2(s, SDHC_NINTR_STATUS_EN, NI_CQE);
		wr2(s, SDHC_NINTR_STATUS, 0xffff);
		wr2(s, SDHC_EINTR_STATUS, 0xffff);
		cqw(q, CQ_CFG, 0);
		cqw(q, CQ_TDLBA, (uint32_t)DMAP_TO_PHYS(q->task));
		cqw(q, CQ_TDLBAU, (uint32_t)(DMAP_TO_PHYS(q->task) >> 32));
		cqw(q, CQ_SSC2, q->rca);
		cqw(q, CQ_ISTE, IS_TCC | IS_ERR);
		cqw(q, CQ_CFG, CFG_ENABLE);
		if (cqr(q, CQ_CTL) & CTL_HALT)
			cqw(q, CQ_CTL, 0);
		cqw(q, CQ_IS, cqr(q, CQ_IS));
		dsb_sy();
		mtx_enter(&s->imtx);
		q->on = 1;
		q->used = q->wait = 0;
		q->nenter++;
		cqw(q, CQ_ISGE, IS_TCC | IS_ERR);
		wr2(s, SDHC_EINTR_SIGNAL_EN, EI_CQE);
		wr2(s, SDHC_NINTR_SIGNAL_EN, NI_CQE);
		mtx_leave(&s->imtx);
		return 0;
	}

	mtx_enter(&s->imtx);
	wr2(s, SDHC_NINTR_SIGNAL_EN, 0);
	wr2(s, SDHC_EINTR_SIGNAL_EN, 0);
	cqw(q, CQ_ISGE, 0);
	q->on = 0;
	mtx_leave(&s->imtx);
	cqw(q, CQ_CTL, CTL_HALT);
	for (i = 0; i < 100000 && !(cqr(q, CQ_CTL) & CTL_HALT); i++)
		delay(1);
	if (i == 100000) {
		printf("%s: the queue does not halt\n", s->name);
		q->err = 1;
	}
	if (q->err) {
		cqw(q, CQ_CTL, CTL_HALT | CTL_CLEAR);
		delay(100);
	}
	cqw(q, CQ_ISTE, 0);
	cqw(q, CQ_CFG, 0);
	wr2(s, SDHC_NINTR_STATUS_EN, 0xffff);
	wr2(s, SDHC_NINTR_STATUS, 0xffff);
	wr2(s, SDHC_EINTR_STATUS, 0xffff);
	wr1(s, SDHC_HOST_CTL,
	    rd1(s, SDHC_HOST_CTL) & ~HC_DMA_MASK);
	if (q->err) {
		sdhc_recover(s);
		/* discard whatever the card still has queued */
		sdhc_cmd(s, MMC_CMDQ_TASK_MGMT, 1, CMD_RESP_48_BUSY | CMD_CRC |
		    CMD_INDEX, NULL);
	}
	if ((err = sdhc_ext_write(s, EXT_CMDQ_MODE, 0)) != 0) {
		printf("%s: leaving queue mode: error %d\n", s->name, err);
		sdhc_recover(s);
		err = sdhc_ext_write(s, EXT_CMDQ_MODE, 0);
	}
	return err;
}

/* One task: n pieces of memory, in whole cache lines, from or to sec on. */
static int
cq_task(struct sdhc *s, uint32_t sec, const struct cqseg *sg, int n, int rd)
{
	struct sdhc_cq *q = s->cq;
	size_t len = 0;
	uint64_t end;
	uint32_t bit;
	uint8_t *d;
	int slot, nd = 0, err;

	for (int i = 0; i < n; i++) {
		len += sg[i].len;
		nd += howmany(sg[i].len, CQSEG);
	}
	if (len == 0 || nd > SLOTDESC / 16)
		return EINVAL;

	mtx_enter(&s->imtx);
	while (!q->err && q->used == (1U << q->depth) - 1) {
		q->slotwait++;
		msleep(&q->slotwait, &s->imtx, 0, "cqslot", 0);
		q->slotwait--;
	}
	if (q->err) {
		mtx_leave(&s->imtx);
		return EIO;
	}
	slot = __builtin_ctz(~q->used);
	bit = 1U << slot;
	q->used |= bit;
	mtx_leave(&s->imtx);

	d = q->xfer + slot * SLOTDESC;
	nd = 0;
	for (int i = 0; i < n; i++) {
		paddr_t pa = DMAP_TO_PHYS(sg[i].va);

		dcache_wbinv_poc((vaddr_t)sg[i].va, sg[i].len);
		for (size_t o = 0; o < sg[i].len; o += CQSEG) {
			size_t l = MIN(CQSEG, sg[i].len - o);
			uint32_t *w = (uint32_t *)(d + nd++ * 16);

			w[0] = D_VALID | D_ACT(4) | (uint32_t)l << 16 |
			    (i == n - 1 && o + l == sg[i].len ? D_END : 0);
			w[1] = (uint32_t)(pa + o);
			w[2] = (uint32_t)((pa + o) >> 32);
			w[3] = 0;
		}
	}
	dcache_wb_poc((vaddr_t)d, nd * 16);

	/*
	 * Tasks share cache lines, and the card's side never writes them:
	 * cleaning one while another CPU fills its neighbour is harmless.
	 */
	uint32_t *t = (uint32_t *)(q->task + slot * TASKSIZE);
	t[0] = (uint32_t)(D_VALID | D_END | D_INT | D_ACT(5) |
	    (rd ? D_READ : D_PRIO) | (uint64_t)(len / 512) << 16);
	t[1] = sec;
	t[2] = D_VALID | D_ACT(6);
	t[3] = (uint32_t)DMAP_TO_PHYS(d);
	t[4] = (uint32_t)(DMAP_TO_PHYS(d) >> 32);
	t[5] = 0;
	dcache_wb_poc((vaddr_t)t, TASKSIZE);
	dsb_sy();

	mtx_enter(&s->imtx);
	if (rd)
		q->nread++;
	else {
		q->nwrite++;
		s->unflushed = 1;
	}
	if (!q->err) {
		q->wait |= bit;
		cqw(q, CQ_TDBR, bit);
	}
	if (s->inject == 2 || (s->inject == 3 && !rd)) {
		/* test hook: fail with tasks queued (3: with a write) */
		s->inject = 0;
		printf("%s: injecting a queue error\n", s->name);
		q->err = 1;
		cq_poll(s);
	}
	end = nsecuptime() + (rd ? 3 : 10) * 1000000000ULL;
	while (q->wait & bit) {
		if (s->irq && disk_io_can_sleep())
			msleep(&q->chan[slot], &s->imtx, 0, "cqio", 2);
		else {
			mtx_leave(&s->imtx);
			delay(5);
			mtx_enter(&s->imtx);
		}
		if (!(q->wait & bit))
			break;
		cq_poll(s);
		if ((q->wait & bit) && nsecuptime() > end) {
			printf("%s: queued %s block %u timed out\n",
			    s->name, rd ? "read of" : "write to", sec);
			q->err = 1;
			cq_poll(s);	/* everybody out */
		}
	}
	err = q->err ? EIO : 0;
	/* after an error the card may still use this memory: hold on until
	 * sdhc_cq_mode() has stopped the queue */
	q->used &= ~bit;
	if (q->slotwait)
		wakeup(&q->slotwait);
	mtx_leave(&s->imtx);
	if (rd)
		for (int i = 0; i < n; i++)
			dcache_inv_poc((vaddr_t)sg[i].va, sg[i].len);
	return err;
}

/* Is on the card what was written?  No news is good news. */
static int
cq_readback(struct sdhc *s, uint32_t sec, const struct cqseg *sg, int n,
    size_t len)
{
	struct sdhc_cq *q = s->cq;
	struct cqseg to = { malloc(len, M_TEMP, M_NOWAIT), len };
	uint8_t *at = to.va;
	int err = 0;

	/* no waiting for memory: that may need this very disk */
	if (to.va == NULL)
		return 0;
	if ((vaddr_t)to.va % 64 == 0 &&
	    (err = cq_task(s, sec, &to, 1, 1)) == 0)
		for (int i = 0; i < n; at += sg[i++].len)
			if (memcmp(at, sg[i].va, sg[i].len) != 0)
				err = EIO;
	if (err) {
		printf("%s: queued write to block %u reads back wrong\n",
		    s->name, sec);
		mtx_enter(&s->imtx);
		q->err = 1;
		cq_poll(s);
		mtx_leave(&s->imtx);
	}
	free(to.va, M_TEMP, len);
	return err;
}

/*
 * Read or write n adjacent buffers through the queue; any number of threads
 * at a time.  0: done, and biodone() called.  Else nothing was completed.
 */
int
sdhc_cq_io(struct disk *dk, struct buf **bufs, int n)
{
	struct sdhc *s = dk->dk_softc;
	struct sdhc_cq *q = s->cq;
	uint32_t sec = (uint32_t)bufs[0]->b_rawblkno;
	int rd = (bufs[0]->b_flags & B_READ) != 0, err;
	struct cqseg sg[MAXRUNBUFS];
	size_t len = 0, off, l;

	if (n > MAXRUNBUFS || (!rd && (!s->writable || s->verify_left != 0)))
		return EINVAL;
	for (int i = 0; i < n; i++) {
		if (!sdhc_dma_direct(s, bufs[i]) ||
		    bufs[i]->b_rawblkno != (daddr_t)(sec + len / 512))
			return EINVAL;
		sg[i].va = bufs[i]->b_data;
		sg[i].len = bufs[i]->b_bcount;
		len += sg[i].len;
	}
	if (!rd) {
		/* what did not change at either end stays out */
		buf_dirty(bufs[n - 1], &off, &l);
		len -= sg[n - 1].len - (off + l);
		sg[n - 1].len = off + l;
		buf_dirty(bufs[0], &off, &l);
		sg[0].va += off;
		sg[0].len -= off;
		len -= off;
		sec += off / 512;
	}
	if ((err = cq_task(s, sec, sg, n, rd)) != 0)
		return err;
	/* a program's own memory (B_RAW) may have changed meanwhile */
	if (!rd && q->verify > 0 && !(bufs[0]->b_flags & B_RAW) &&
	    disk_io_can_sleep()) {
		if (--q->verify == 0)
			printf("%s: first %d queued writes verified\n",
			    s->name, CQ_VERIFY);
		if ((err = cq_readback(s, sec, sg, n, len)) != 0)
			return err;
	}
	for (int i = 0; i < n; i++) {
		bufs[i]->b_resid = 0;
		biodone(bufs[i]);
	}
	return 0;
}

/* NSLOT reads from all over the disk at once, against the ordinary way. */
static const char *
cq_selftest(struct sdhc *s, uint32_t secs)
{
	struct sdhc_cq *q = s->cq;
	const int blks = 24;			/* 12 KiB */
	const char *why = NULL;
	uint8_t *a, *b, *d;
	uint32_t at[NSLOT], all = (1U << q->depth) - 1;
	paddr_t pa = uvm_pages_alloc(6, UVM_ZERO);	/* 256 KiB */

	if (pa == 0)
		return "no memory";
	b = (uint8_t *)PHYS_TO_DMAP(pa);
	a = malloc(blks * 512, M_TEMP, M_WAITOK);
	memset(b, 0xa5, 256 * 1024);
	dcache_wbinv_poc((vaddr_t)b, 256 * 1024);
	if (sdhc_cq_mode(s, 1) != 0) {
		why = "could not be enabled";
		goto out;
	}
	mtx_enter(&s->imtx);
	for (int i = 0; i < q->depth; i++) {
		uint32_t *t = (uint32_t *)(q->task + i * TASKSIZE), *w;
		paddr_t to = pa + i * 16384;

		/* the start (partition table) and pieces further on */
		at[i] = i == 0 ? 0 : (secs / NSLOT) * i / 8 + i * 8;
		d = q->xfer + i * SLOTDESC;
		w = (uint32_t *)d;
		w[0] = D_VALID | D_ACT(4) | D_END | (uint32_t)blks * 512 << 16;
		w[1] = (uint32_t)to;
		w[2] = (uint32_t)(to >> 32);
		w[3] = 0;
		t[0] = (uint32_t)(D_VALID | D_END | D_INT | D_ACT(5) | D_READ |
		    (uint64_t)blks << 16);
		t[1] = at[i];
		t[2] = D_VALID | D_ACT(6);
		t[3] = (uint32_t)DMAP_TO_PHYS(d);
		t[4] = (uint32_t)(DMAP_TO_PHYS(d) >> 32);
		t[5] = 0;
		dcache_wb_poc((vaddr_t)d, 16);
	}
	dcache_wb_poc((vaddr_t)q->task, PAGE_SIZE);
	dsb_sy();
	q->wait = all;
	cqw(q, CQ_TDBR, all);
	for (int us = 0; q->wait != 0 && us < 500000; us += 10) {
		delay(10);
		cq_poll(s);
	}
	if (q->wait != 0) {
		printf("%s: queue: tasks %#x of %#x not done, cqis %#x tdbr "
		    "%#x\n", s->name, q->wait, all, cqr(q, CQ_IS),
		    cqr(q, CQ_TDBR));
		q->err = 1;
		q->wait = 0;
	}
	mtx_leave(&s->imtx);
	if (q->err)
		why = "queued reads failed";
	if (sdhc_cq_mode(s, 0) != 0)
		why = "could not be left";
	dcache_inv_poc((vaddr_t)b, 256 * 1024);
	for (int i = 0; i < q->depth && why == NULL; i++) {
		if (sdhc_check_read(s, at[i], a, blks) != 0)
			why = "ordinary reads fail afterwards";
		else if (memcmp(a, b + i * 16384, blks * 512) != 0)
			why = "queued reads differ";
		else if (b[i * 16384 + blks * 512] != 0xa5)
			why = "a queued read went too far";
	}
out:
	free(a, M_TEMP, blks * 512);
	uvm_pages_free(pa, 6);
	return why;
}

/* ext: the card's EXT_CSD.  Only with ordinary DMA working. */
void
sdhc_cq_attach(struct sdhc *s, const uint8_t *ext, uint32_t secs)
{
	struct sdhc_cq *q;
	const char *why;
	paddr_t t, x;

	if (s->cq_base == 0 || s->rca == 0 || !s->dma || !s->dma64)
		return;
	if (ext[192] < 8 || !(ext[EXT_CMDQ_SUPP] & 1)) {
		printf("%s: the card has no command queue\n", s->name);
		return;
	}
	q = malloc(sizeof(*q), M_DEVBUF, M_WAITOK | M_ZERO);
	t = uvm_page_alloc_pa(UVM_ZERO);
	x = uvm_pages_alloc(3, UVM_ZERO);	/* NSLOT * SLOTDESC */
	if (t == 0 || x == 0) {
		printf("%s: no memory for the queue\n", s->name);
		return;
	}
	q->base = s->cq_base;
	q->rca = s->rca;
	q->verify = CQ_VERIFY;
	q->task = (uint8_t *)PHYS_TO_DMAP(t);
	q->xfer = (uint8_t *)PHYS_TO_DMAP(x);
	q->depth = MIN(NSLOT, (ext[EXT_CMDQ_DEPTH] & 31) + 1);
	cqw(q, CQ_MSM_CFG1, cqr(q, CQ_MSM_CFG1) | CFG1_NO_RESET);
	s->cq = q;
	why = cq_selftest(s, secs);
	printf("%s: command queue v%#x, card depth %d, using %d: %s\n", s->name,
	    cqr(q, 0), (ext[EXT_CMDQ_DEPTH] & 31) + 1, q->depth,
	    why ? why : "ok");
	if (why)
		s->cq = NULL;
}
