/*
 * WCN3990 Wi-Fi: the way to the firmware.  MIT license, see LICENSE.
 *
 * The Wi-Fi firmware runs on the modem processor and is started by
 * modemd(8).  Twelve copy engines carry messages between its memory and
 * ours, each a ring of descriptors in one direction (or both).  Over them
 * runs HTC, numbered endpoints with flow control: one for its own messages,
 * one for WMI (commands and events), one for HTT (data frames).
 *
 * Register layout, descriptors and the order of things as in Linux's
 * ath10k driver (ISC license), which knows this device as "snoc".
 *
 * All of the driver runs in one thread; interrupts only wake it up.
 */
#include <sys/net_compat.h>
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/device.h>
#include <sys/mbuf.h>
#include <sys/mutex.h>
#include <sys/socket.h>
#include <net/if.h>
#include <net/if_var.h>
#include <net/if_media.h>
#include <netinet/in.h>
#include <netinet/if_ether.h>
#include <net80211/ieee80211_var.h>
#include <machine/cpufunc.h>
#include <machine/intr.h>
#include <machine/pmap.h>
#include <dev/ofw/fdt.h>
#include <dev/ofw/openfirm.h>
#include <dev/qcom/qcom.h>
#include <dev/qcom/qcwcn.h>
#include <uvm/uvm_page.h>

#define CE(n)			(0x240000 + 0x1000 * (n))
#define CE_SRC_BASE		0x00	/* low, high */
#define CE_SRC_SIZE		0x08
#define CE_DST_BASE		0x0c
#define CE_DST_SIZE		0x14
#define CE_CTRL1		0x18
#define  CTRL1_DMAX		0xffff
#define  CTRL1_SRC_SWAP		(1U << 17)
#define  CTRL1_DST_SWAP		(1U << 18)
#define  CTRL1_RRI		(1U << 19) /* read indices to memory, too */
#define CE_HOST_IE		0x2c
#define CE_HOST_IS		0x30
#define CE_MISC_IE		0x34
#define CE_SRC_WR		0x3c
#define CE_DST_WR		0x40
#define CE_SRC_RD		0x44
#define CE_DST_RD		0x48
#define CE_SRC_WM		0x4c
#define CE_DST_WM		0x50
#define CE_RRI_LOW		0x24c004
#define CE_RRI_HIGH		0x24c008
#define DESC_GATHER		1	/* more follows; also bit 31 of hi */
#define DESC_GATHER_HI		(1U << 31)

/* ring sizes on our side; engines not listed are not ours */
static const struct { uint16_t tx, rx, size; } ce_conf[WCN_NCE] = {
	[0] = { 16, 0, 2048 },		/* HTC control, to the firmware */
	[1] = { 0, 128, 2048 },		/* HTT over HTC, from it */
	[2] = { 0, 64, 2048 },		/* WMI and HTC control, from it */
	[3] = { 32, 0, 2048 },		/* WMI, to it */
	[4] = { 1024, 0, 256 },		/* HTT, to it; doesn't interrupt */
	[5] = { 0, 128, 512 },		/* HTT without HTC, from it */
	[9] = { 0, 128, 2048 },		/* HTT over HTC */
	[10] = { 0, 128, 2048 },
};

enum { HTC_READY = 1, HTC_CONNECT, HTC_CONNECTED, HTC_SETUP, HTC_SETUP_EX };
#define HTC_F_CREDIT_UPDATE	1
#define HTC_F_TRAILER		2
#define SVC_CTRL		0x001
#define SVC_WMI			0x100
#define SVC_HTT			0x300
#define CONN_NO_FLOW_CTRL	(1 << 3)

struct htc_hdr {
	uint8_t	 ep, flags;
	uint16_t len;
	uint8_t	 trailer, seq;
	uint16_t pad;
};

static uint32_t
rd(struct wcn *sc, uint32_t r)
{
	return mmio_read32(sc->base + r);
}

static void
wr(struct wcn *sc, uint32_t r, uint32_t v)
{
	mmio_write32(sc->base + r, v);
}

void *
wcn_dma_alloc(size_t len, paddr_t *pa)
{
	int order = 0;

	while ((PAGE_SIZE << order) < len)
		order++;
	if ((*pa = uvm_pages_alloc(order, UVM_ZERO)) == 0)
		return NULL;
	dcache_wbinv_poc(PHYS_TO_DMAP(*pa), PAGE_SIZE << order);
	return (void *)pmap_mapdev_attr(*pa, len, PMAP_CACHE_NC);
}

/* --- copy engines --- */

static int
ring_alloc(struct wcn_ring *r, int n, int bufs)
{
	r->n = n;
	r->desc = wcn_dma_alloc(n * sizeof(struct wcn_desc), &r->desc_pa);
	if (r->desc == NULL)
		return ENOMEM;
	if (bufs == 0)
		return 0;
	r->buf = wcn_dma_alloc(bufs * WCN_CE_BUF, &r->buf_pa);
	return r->buf == NULL ? ENOMEM : 0;
}

/* the hardware may have the ring back */
static void
rx_post(struct wcn *sc, int ce, uint32_t i)
{
	struct wcn_ring *r = &sc->rx[ce];

	r->desc[i].len = 0;
	r->desc[i].addr = (uint32_t)(r->buf_pa + i * WCN_CE_BUF);
	r->desc[i].hi = (uint32_t)((r->buf_pa + i * WCN_CE_BUF) >> 32) & 0x1f;
}

static int
ce_init(struct wcn *sc, int i)
{
	uint32_t c = CE(i), v;
	struct wcn_ring *r;

	wr(sc, c + CE_CTRL1, rd(sc, c + CE_CTRL1) | CTRL1_RRI);
	wr(sc, c + CE_MISC_IE, 0);
	wr(sc, c + CE_HOST_IE, 0);
	if (ce_conf[i].tx) {
		r = &sc->tx[i];
		/* engine 4 gets a few buffers for messages other than data */
		if (r->n == 0 && ring_alloc(r, ce_conf[i].tx,
		    i == 4 ? 16 : ce_conf[i].tx))
			return ENOMEM;
		r->sw = rd(sc, c + CE_SRC_RD) & (r->n - 1);
		r->wr = rd(sc, c + CE_SRC_WR) & (r->n - 1);
		wr(sc, c + CE_SRC_BASE, (uint32_t)r->desc_pa);
		wr(sc, c + CE_SRC_BASE + 4, (uint32_t)(r->desc_pa >> 32) & 0x1f);
		wr(sc, c + CE_SRC_SIZE, r->n);
		v = rd(sc, c + CE_CTRL1) & ~(CTRL1_DMAX | CTRL1_SRC_SWAP);
		wr(sc, c + CE_CTRL1, v | ce_conf[i].size);
		wr(sc, c + CE_SRC_WM, r->n);		/* low 0, high n */
	}
	if (ce_conf[i].rx) {
		r = &sc->rx[i];
		if (r->n == 0 && ring_alloc(r, ce_conf[i].rx, ce_conf[i].rx))
			return ENOMEM;
		r->sw = rd(sc, c + CE_DST_RD) & (r->n - 1);
		r->wr = rd(sc, c + CE_DST_WR) & (r->n - 1);
		wr(sc, c + CE_DST_BASE, (uint32_t)r->desc_pa);
		v = rd(sc, c + CE_DST_BASE + 4) & ~0x1fU;
		wr(sc, c + CE_DST_BASE + 4,
		    v | ((uint32_t)(r->desc_pa >> 32) & 0x1f));
		wr(sc, c + CE_DST_SIZE, r->n);
		wr(sc, c + CE_CTRL1, rd(sc, c + CE_CTRL1) & ~CTRL1_DST_SWAP);
		wr(sc, c + CE_DST_WM, r->n);
	}
	return 0;
}

static void
ce_start_rx(struct wcn *sc, int i)
{
	struct wcn_ring *r = &sc->rx[i];

	for (uint32_t k = 0; k < r->n; k++)
		rx_post(sc, i, k);
	r->wr = (r->sw - 1) & (r->n - 1);	/* all but one */
	dsb_sy();
	wr(sc, CE(i) + CE_DST_WR, r->wr);
}

/* where the index of what we have sent goes: these stay awake */
static uint32_t
shadow_reg(int ce)
{
	return ce == 0 ? 0x32000 : ce == 3 ? 0x3200c : 0x32010;
}

static uint32_t
tx_room(struct wcn *sc, int ce)
{
	struct wcn_ring *r = &sc->tx[ce];

	if (sc->rri[ce] != 0xffffffff)
		r->sw = sc->rri[ce] & 0xffff & (r->n - 1);
	return (r->sw - 1 - r->wr) & (r->n - 1);
}

static void
tx_desc(struct wcn_ring *r, paddr_t pa, size_t len, int more)
{
	volatile struct wcn_desc *d = &r->desc[r->wr];

	d->addr = (uint32_t)pa;
	d->hi = ((uint32_t)(pa >> 32) & 0x1f) | (more ? DESC_GATHER_HI : 0);
	d->len = (uint16_t)len;
	d->flags = more ? DESC_GATHER : 0;
	r->wr = (r->wr + 1) & (r->n - 1);
}

static void
tx_kick(struct wcn *sc, int ce)
{
	dsb_sy();
	wr(sc, shadow_reg(ce), sc->tx[ce].wr);
}

/* --- HTC --- */

static const uint8_t ep_ce[NEP] = { [EP_CTRL] = 0, [EP_WMI] = 3, [EP_HTT] = 4 };

int
wcn_htc_send(struct wcn *sc, int ep, const void *p, size_t len)
{
	int ce = ep_ce[ep], need;
	struct wcn_ring *r = &sc->tx[ce];
	struct htc_hdr h = { .ep = sc->ep[ep].id, .len = (uint16_t)len };
	uint32_t slot;

	if (sc->dead || len + sizeof(h) > WCN_CE_BUF)
		return sc->dead ? EIO : EMSGSIZE;
	if (ep == EP_WMI) {
		need = (int)howmany(len + sizeof(h), sc->credit_size);
		for (int i = 0; sc->credits < need; i++) {
			volatile int never = 0;

			if (i == 300) {
				printf("wcn: the firmware takes no commands\n");
				sc->dead = 1;
				return ETIMEDOUT;
			}
			wcn_wait(sc, &never, 10);
		}
		sc->credits -= need;
		h.flags = HTC_F_CREDIT_UPDATE;
	}
	if (tx_room(sc, ce) == 0)
		return ENOBUFS;
	h.seq = sc->ep[ep].seq++;
	slot = r->wr % (ce == 4 ? 16 : r->n);
	memcpy(r->buf + slot * WCN_CE_BUF, &h, sizeof(h));
	memcpy(r->buf + slot * WCN_CE_BUF + sizeof(h), p, len);
	tx_desc(r, r->buf_pa + slot * WCN_CE_BUF, len + sizeof(h), 0);
	tx_kick(sc, ce);
	return 0;
}

/* a data frame: its HTC and HTT headers, and the start of the frame */
int
wcn_htt_data(struct wcn *sc, paddr_t hdr, size_t hlen, paddr_t data,
    size_t dlen)
{
	if (tx_room(sc, 4) < 2)
		return ENOBUFS;
	tx_desc(&sc->tx[4], hdr, hlen, 1);
	tx_desc(&sc->tx[4], data, dlen, 0);
	tx_kick(sc, 4);
	return 0;
}

static void
htc_input(struct wcn *sc, const uint8_t *p, size_t len)
{
	struct htc_hdr h;
	const uint8_t *t;
	size_t n;

	if (len < sizeof(h))
		return;
	memcpy(&h, p, sizeof(h));
	p += sizeof(h);
	len -= sizeof(h);
	if (h.len > len)
		return;
	len = h.len;
	if (h.flags & HTC_F_TRAILER) {
		if (h.trailer > len)
			return;
		len -= h.trailer;
		/* records: number, length, 2 unused; 1 = credits returned */
		for (t = p + len, n = h.trailer; n >= 4 && t[1] <= n - 4;
		    n -= 4 + t[1], t += 4 + t[1])
			for (int i = 0; t[0] == 1 && i + 4 <= t[1]; i += 4)
				if (t[4 + i] == sc->ep[EP_WMI].id)
					sc->credits += t[5 + i];
	}
	if (len == 0)
		return;
	if (h.ep == 0) {
		sc->ctl_len = 0;
		memcpy(sc->ctl, p, MIN(len, sizeof(sc->ctl)));
		sc->ctl_len = (int)MIN(len, sizeof(sc->ctl));
	} else if (h.ep == sc->ep[EP_WMI].id)
		wcn_wmi_input(sc, p, len);
	else if (h.ep == sc->ep[EP_HTT].id)
		wcn_htt_input(sc, p, len);
}

static int
ce_rx(struct wcn *sc, int i)
{
	static uint8_t b[WCN_CE_BUF] __attribute__((aligned(8)));
	struct wcn_ring *r = &sc->rx[i];
	int n = 0;
	uint32_t len;

	if (r->n == 0)
		return 0;
	while ((len = r->desc[r->sw].len) != 0) {
		dmb_sy();
		if (len <= ce_conf[i].size) {
			/* out first; the handlers must not wait */
			memcpy(b, r->buf + r->sw * WCN_CE_BUF, len);
		} else
			len = 0;
		rx_post(sc, i, r->sw);
		r->wr = r->sw;
		r->sw = (r->sw + 1) & (r->n - 1);
		dsb_sy();
		wr(sc, CE(i) + CE_DST_WR, r->wr);
		n++;
		if (len == 0)
			continue;
		if (i != 5)
			htc_input(sc, b, len);
		else if (len > sizeof(struct htc_hdr))
			wcn_htt_input(sc, b + sizeof(struct htc_hdr),
			    len - sizeof(struct htc_hdr));
	}
	return n;
}

void
wcn_service(struct wcn *sc)
{
	uint32_t todo;

	if (sc->dead)
		return;
	mtx_enter(&sc->mtx);
	todo = sc->pending;
	sc->pending = 0;
	mtx_leave(&sc->mtx);
	for (int i = 0; i < WCN_NCE; i++) {
		if (!(todo & (1U << i)))
			continue;
		wr(sc, CE(i) + CE_HOST_IS, 0x1f);
		ce_rx(sc, i);
		dsb_sy();
		wr(sc, CE(i) + CE_HOST_IE, 1);
	}
}

/*
 * Work until *flag is set, at most ms milliseconds, with the driver's lock
 * held.  The handlers of what comes in must not call this.
 */
int
wcn_wait(struct wcn *sc, volatile int *flag, int ms)
{
	uint64_t end = getnsecuptime() + ms * 1000000ULL;

	for (;;) {
		wcn_service(sc);
		if (*flag)
			return 0;
		if (sc->dead)
			return EIO;
		if (getnsecuptime() >= end)
			return ETIMEDOUT;
		mtx_enter(&sc->mtx);
		if (sc->pending == 0)
			msleep_nsec(&sc->pending, &sc->mtx, 0, "wcnwait",
			    5000000ULL);
		mtx_leave(&sc->mtx);
	}
}

void
wcn_wakeup(struct wcn *sc)
{
	mtx_enter(&sc->mtx);
	sc->work = 1;
	mtx_leave(&sc->mtx);
	wakeup(&sc->pending);
}

static struct ce_irq { struct wcn *sc; int ce, irq; } irqs[WCN_NCE];

static int
wcn_intr(void *arg, struct trapframe *tf)
{
	struct ce_irq *q = arg;

	if (q->sc->dead) {
		intr_disable_irq(q->irq);
		return 1;
	}
	wr(q->sc, CE(q->ce) + CE_HOST_IE, 0);	/* until it's been handled */
	mtx_enter(&q->sc->mtx);
	q->sc->pending |= 1U << q->ce;
	mtx_leave(&q->sc->mtx);
	wakeup(&q->sc->pending);
	return 1;
}

/*
 * Without firmware nobody may touch the registers: while the modem starts
 * again the engines interrupt but have no clock, and an access to them never
 * ends.  So their interrupts must be off, too.
 */
void
wcn_hw_off(struct wcn *sc)
{
	sc->dead = 1;
	dsb_sy();
	for (int i = 0; i < WCN_NCE; i++)
		if (irqs[i].sc != NULL)
			intr_disable_irq(irqs[i].irq);
}

static uint32_t
get16(const uint8_t *p)
{
	return p[0] | (uint32_t)p[1] << 8;
}

static int
htc_connect(struct wcn *sc, int ep, uint16_t service, uint16_t flags)
{
	uint16_t m[4] = { HTC_CONNECT, service, flags, 0 };
	int error;

	sc->ctl_len = 0;
	if ((error = wcn_htc_send(sc, EP_CTRL, m, sizeof(m))) != 0)
		return error;
	if (wcn_wait(sc, &sc->ctl_len, 2000) || sc->ctl_len < 8 ||
	    get16(sc->ctl) != HTC_CONNECTED || sc->ctl[4] != 0) {
		printf("wcn: service %#x: no\n", service);
		return EIO;
	}
	sc->ep[ep].id = sc->ctl[5];
	return 0;
}

/* everything up to the firmware's first event */
int
wcn_hw_start(struct wcn *sc)
{
	static int again;		/* after a crash: all is there */
	int node = fdt_find_compatible("qcom,wcn3990-wifi"), type, cb, error;
	uint32_t iommus[3];
	struct fdt_reg reg;
	uint16_t m[8] = { HTC_SETUP_EX };

	if (node <= 0 || fdt_get_reg(fdt_node(node), 0, &reg) ||
	    OF_getpropintarray(node, "iommus", iommus, sizeof(iommus)) < 8)
		return ENXIO;
	if (!again && qcsmmu_dma_direct(iommus[0], iommus[1], &cb) != 0 &&
	    qcsmmu_dma_new(iommus[0], iommus[1], iommus[2]) != 0) {
		printf("wcn: no way through the SMMU\n");
		return ENXIO;
	}
	if (!again)
		sc->base = pmap_mapdev(reg.addr, reg.size);
	if (!again && (sc->rri = wcn_dma_alloc(PAGE_SIZE, &sc->rri_pa)) == NULL)
		return ENOMEM;
	wr(sc, CE_RRI_LOW, (uint32_t)sc->rri_pa);
	wr(sc, CE_RRI_HIGH, (uint32_t)(sc->rri_pa >> 32) & 0x1f);
	for (int i = 0; i < WCN_NCE; i++)
		if ((error = ce_init(sc, i)) != 0)
			return error;
	/* until the first update, they stand where they started */
	for (int i = 0; i < WCN_NCE; i++)
		sc->rri[i] = sc->tx[i].sw | sc->rx[i].sw << 16;
	for (int i = 0; i < WCN_NCE; i++) {
		int irq = fdt_intr_decode(node, i, &type);

		if (ce_conf[i].rx == 0)
			continue;
		if (irq < 0)
			return ENXIO;
		irqs[i] = (struct ce_irq){ sc, i, irq };
		if (again)
			intr_enable_irq(irq);
		else if (intr_establish(irq, type, wcn_intr, &irqs[i],
		    "wcn") == NULL)
			return ENXIO;
		wr(sc, CE(i) + CE_HOST_IE, 1);
	}
	again = 1;
	for (int i = 0; i < WCN_NCE; i++)
		if (ce_conf[i].rx)
			ce_start_rx(sc, i);

	if (wcn_wait(sc, &sc->ctl_len, 3000) || sc->ctl_len < 8 ||
	    get16(sc->ctl) != HTC_READY) {
		printf("wcn: the firmware is not ready (%d)\n", sc->ctl_len);
		return ETIMEDOUT;
	}
	sc->credit_size = (int)get16(sc->ctl + 4);
	printf("wcn: firmware ready, %u credits of %d bytes\n",
	    get16(sc->ctl + 2), sc->credit_size);
	if (sc->credit_size == 0)
		return EIO;
	sc->credits = 1;
	if ((error = htc_connect(sc, EP_HTT, SVC_HTT, CONN_NO_FLOW_CTRL)) ||
	    (error = htc_connect(sc, EP_WMI, SVC_WMI, 1 << 8)))
		return error;
	return wcn_htc_send(sc, EP_CTRL, m, 12);
}
