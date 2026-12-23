/*
 * virtio console (device 3) over virtio-mmio (version 2 / "modern"),
 * for QEMU: /dev/ttyV<n>.  Only port 0 is used: the MULTIPORT feature
 * is not negotiated, so QEMU keeps a single console port and drops the
 * control messages it would send on the (unconfigured) control
 * queues.  That gives a plain tty without the port-management
 * protocol; more ports can be added later if needed.
 *
 * Queues: 0 is port 0 receive, 1 is port 0 transmit.  The ring pages
 * and the data buffers are one contiguous DMA allocation each, all
 * cache-coherent like the other virtio drivers.
 *
 * Input arrives on the used ring of queue 0 and goes to tty_rint()
 * straight from the interrupt handler; output is queued by the tty
 * layer in t_outq and flushed to queue 1 in batches of up to TXBSZ
 * bytes per descriptor, refilled from a task when descriptors come
 * back.
 */
#include <sys/systm.h>
#include <sys/malloc.h>
#include <sys/proc.h>
#include <sys/device.h>
#include <sys/conf.h>
#include <sys/fcntl.h>
#include <sys/tty.h>
#include <sys/task.h>
#include <sys/mutex.h>
#include <sys/uio.h>
#include <sys/vnode.h>
#include <machine/cpufunc.h>
#include <machine/pmap.h>
#include <machine/intr.h>
#include <dev/ofw/fdt.h>
#include <dev/ofw/openfirm.h>
#include <uvm/uvm_page.h>

#define VIRTIO_MAGIC		0x000
#define VIRTIO_VERSION		0x004
#define VIRTIO_DEVICE_ID	0x008
#define VIRTIO_DEV_FEATURES	0x010
#define VIRTIO_DEV_FEATURES_SEL	0x014
#define VIRTIO_DRV_FEATURES	0x020
#define VIRTIO_DRV_FEATURES_SEL	0x024
#define VIRTIO_QUEUE_SEL	0x030
#define VIRTIO_QUEUE_NUM_MAX	0x034
#define VIRTIO_QUEUE_NUM	0x038
#define VIRTIO_QUEUE_READY	0x044
#define VIRTIO_QUEUE_NOTIFY	0x050
#define VIRTIO_INT_STATUS	0x060
#define VIRTIO_INT_ACK		0x064
#define VIRTIO_STATUS		0x070
#define VIRTIO_QUEUE_DESC_LO	0x080
#define VIRTIO_QUEUE_DESC_HI	0x084
#define VIRTIO_QUEUE_AVAIL_LO	0x090
#define VIRTIO_QUEUE_AVAIL_HI	0x094
#define VIRTIO_QUEUE_USED_LO	0x0a0
#define VIRTIO_QUEUE_USED_HI	0x0a4

#define ST_ACK		1
#define ST_DRIVER	2
#define ST_DRIVER_OK	4
#define ST_FEATURES_OK	8

#define F_VERSION_1	32		/* feature bit */

#define QSIZE		64
#define RXBSZ		2048		/* one receive buffer per descriptor */
#define TXBSZ		4096		/* one transmit buffer per descriptor */
#define MAXVCONS	4

struct vring_desc {
	uint64_t addr;
	uint32_t len;
	uint16_t flags;
	uint16_t next;
};
#define VRING_DESC_F_WRITE	2

struct vring_avail {
	uint16_t flags, idx, ring[QSIZE], used_event;
};

struct vring_used_elem {
	uint32_t id, len;
};

struct vring_used {
	uint16_t flags, idx;
	struct vring_used_elem ring[QSIZE];
	uint16_t avail_event;
};

/* one queue: desc @0, avail @2048, used @4096, two pages */
struct vq {
	paddr_t			 ring_pa;
	struct vring_desc	*desc;
	struct vring_avail	*avail;
	struct vring_used	*used;
	uint16_t		 used_seen;
	uint16_t		 avail_next;
	unsigned int		 inflight;
};

struct viconsole_softc {
	struct device	 sc_dev;
	vaddr_t		 sc_base;
	struct tty	 sc_tty;
	char		 sc_name[16];
	struct vq	 sc_rxq, sc_txq;
	paddr_t		 sc_rx_pa;	/* QSIZE * RXBSZ */
	paddr_t		 sc_tx_pa;	/* QSIZE * TXBSZ */
	uint8_t		*sc_rx;
	uint8_t		*sc_tx;
	struct task	 sc_txtask;
	struct mutex	 sc_txmtx;	/* sc_txq: txfill vs the interrupt */
	unsigned long	 sc_overruns;
};

static struct viconsole_softc *viconsole_units[MAXVCONS];

static inline uint32_t
rd(struct viconsole_softc *sc, uint32_t r)
{
	return mmio_read32(sc->sc_base + r);
}

static inline void
wr(struct viconsole_softc *sc, uint32_t r, uint32_t v)
{
	mmio_write32(sc->sc_base + r, v);
}

static int
vq_setup(struct viconsole_softc *sc, struct vq *q, int idx)
{
	uint8_t *ring;

	q->ring_pa = uvm_pages_alloc(2, UVM_ZERO);		/* 8 KiB */
	if (q->ring_pa == 0)
		return ENOMEM;
	ring = (uint8_t *)PHYS_TO_DMAP(q->ring_pa);
	q->desc = (struct vring_desc *)ring;
	q->avail = (struct vring_avail *)(ring + 2048);
	q->used = (struct vring_used *)(ring + 4096);

	wr(sc, VIRTIO_QUEUE_SEL, idx);
	if (rd(sc, VIRTIO_QUEUE_NUM_MAX) < QSIZE)
		return EINVAL;
	wr(sc, VIRTIO_QUEUE_NUM, QSIZE);
	wr(sc, VIRTIO_QUEUE_DESC_LO, (uint32_t)q->ring_pa);
	wr(sc, VIRTIO_QUEUE_DESC_HI, (uint32_t)(q->ring_pa >> 32));
	wr(sc, VIRTIO_QUEUE_AVAIL_LO, (uint32_t)(q->ring_pa + 2048));
	wr(sc, VIRTIO_QUEUE_AVAIL_HI, (uint32_t)((q->ring_pa + 2048) >> 32));
	wr(sc, VIRTIO_QUEUE_USED_LO, (uint32_t)(q->ring_pa + 4096));
	wr(sc, VIRTIO_QUEUE_USED_HI, (uint32_t)((q->ring_pa + 4096) >> 32));
	wr(sc, VIRTIO_QUEUE_READY, 1);
	return 0;
}

/* append descriptor i to the avail ring; caller notifies once */
static void
vq_post(struct vq *q, int i)
{
	q->avail->ring[q->avail_next % QSIZE] = (uint16_t)i;
	q->avail_next++;
	q->inflight++;
	dmb_sy();
	q->avail->idx = q->avail_next;
	/* the device reads the avail ring behind our back */
	dcache_wb_poc((vaddr_t)q->avail, sizeof(*q->avail));
}

/* ---- receive: queue 0 used descriptors are raw input bytes ---- */

static void
viconsole_rx_one(struct viconsole_softc *sc, uint32_t id, uint32_t len)
{
	uint8_t *b;

	if (id >= QSIZE || len == 0 || len > RXBSZ)
		return;
	b = sc->sc_rx + id * RXBSZ;
	dcache_inv_poc((vaddr_t)b, RXBSZ);
	for (int i = 0; i < (int)len; i++) {
		if (tty_rint(&sc->sc_tty, b[i]) < 0)
			sc->sc_overruns++;
	}
	/* hand the buffer back to the device */
	sc->sc_rxq.desc[id].len = RXBSZ;
	sc->sc_rxq.desc[id].flags = VRING_DESC_F_WRITE;
	dcache_wb_poc((vaddr_t)&sc->sc_rxq.desc[id],
	    sizeof(struct vring_desc));
	vq_post(&sc->sc_rxq, id);
}

static void
viconsole_rx(struct viconsole_softc *sc)
{
	int posted = 0;

	for (;;) {
		struct vring_used_elem *e;
		uint32_t id, len;

		dcache_inv_poc((vaddr_t)&sc->sc_rxq.used->idx, 8);
		if (*(volatile uint16_t *)&sc->sc_rxq.used->idx ==
		    sc->sc_rxq.used_seen)
			break;
		dmb_sy();
		e = &sc->sc_rxq.used->ring[sc->sc_rxq.used_seen % QSIZE];
		dcache_inv_poc((vaddr_t)e, sizeof(*e));
		id = e->id;
		len = e->len;
		sc->sc_rxq.used_seen++;
		sc->sc_rxq.inflight--;
		if (id < QSIZE) {
			if (len > 0 && len <= RXBSZ)
				viconsole_rx_one(sc, id, len);
			else {
				/* keep the buffer even on a bad length */
				sc->sc_rxq.desc[id].len = RXBSZ;
				sc->sc_rxq.desc[id].flags = VRING_DESC_F_WRITE;
				dcache_wb_poc((vaddr_t)&sc->sc_rxq.desc[id],
				    sizeof(struct vring_desc));
				vq_post(&sc->sc_rxq, id);
			}
		}
		posted = 1;
	}
	if (posted) {
		dsb_sy();
		wr(sc, VIRTIO_QUEUE_NOTIFY, 0);
	}
}

/* ---- transmit: drain t_outq into queue 1 ---- */

/* flush what t_outq holds; t_lock held */
static void
viconsole_txfill(struct viconsole_softc *sc)
{
	struct tty *tp = &sc->sc_tty;
	int sent = 0;

	KASSERT(srw_held_excl(&tp->t_lock));
	if (tp->t_state & TS_STOPPED)
		return;
	mtx_enter(&sc->sc_txmtx);
	while (sc->sc_txq.inflight < QSIZE &&
	    ttyq_len(&tp->t_outq) > 0) {
		struct vq *q = &sc->sc_txq;
		int slot = q->avail_next % QSIZE;
		uint8_t *b = sc->sc_tx + slot * TXBSZ;
		int n = ttyq_len(&tp->t_outq), c, i = 0;

		if (n > TXBSZ)
			n = TXBSZ;
		while (i < n && (c = ttyq_get(&tp->t_outq)) >= 0)
			b[i++] = (uint8_t)c;
		n = i;
		if (n == 0)
			break;
		q->desc[slot].len = (uint32_t)n;
		q->desc[slot].flags = 0;
		/* the device reads the buffer and the descriptor */
		dcache_wb_poc((vaddr_t)b, n);
		dcache_wb_poc((vaddr_t)&q->desc[slot],
		    sizeof(struct vring_desc));
		vq_post(q, slot);
		sent = 1;
	}
	if (sent) {
		dsb_sy();
		wr(sc, VIRTIO_QUEUE_NOTIFY, 1);
	}
	mtx_leave(&sc->sc_txmtx);
	ttywakeup(tp, &tp->t_outq);	/* room for writers */
}

/* queue-1 completions free transmit buffers; 1: there is room */
static int
viconsole_txeof(struct viconsole_softc *sc)
{
	struct vq *q = &sc->sc_txq;
	int room;

	mtx_enter(&sc->sc_txmtx);
	for (;;) {
		dcache_inv_poc((vaddr_t)&q->used->idx, 8);
		if (*(volatile uint16_t *)&q->used->idx == q->used_seen)
			break;
		q->used_seen++;
		q->inflight--;
	}
	room = q->inflight < QSIZE;
	mtx_leave(&sc->sc_txmtx);
	return room;
}

static void
viconsole_txtask(void *arg)
{
	struct viconsole_softc *sc = arg;

	srw_enter(&sc->sc_tty.t_lock);
	viconsole_txfill(sc);
	srw_exit(&sc->sc_tty.t_lock);
}

static void
viconsole_start(struct tty *tp)
{
	viconsole_txfill(tp->t_sc);
}

static void
viconsole_oproc(struct tty *tp, int c)
{
	ttyq_put(&tp->t_outq, c);
}

/* ---- interrupt ---- */

static int
viconsole_intr(void *arg, struct trapframe *tf)
{
	struct viconsole_softc *sc = arg;
	uint32_t st;

	/*
	 * Loop until the status register reads clear: a completion that
	 * lands between the ack and the next read would otherwise be
	 * lost -- the device does not raise a fresh interrupt for a used
	 * buffer whose status bit was already consumed.
	 */
	while ((st = rd(sc, VIRTIO_INT_STATUS)) != 0) {
		wr(sc, VIRTIO_INT_ACK, st);
		if (st & 1) {	/* used buffer: could be either queue */
			viconsole_rx(sc);
			if (viconsole_txeof(sc))
				task_add(systq, &sc->sc_txtask);
		}
	}
	return 1;
}

/* ---- device nodes ---- */

static struct viconsole_softc *
viconsole_sc(dev_t dev)
{
	int u = minor(dev);

	return (u >= 0 && u < MAXVCONS) ? viconsole_units[u] : NULL;
}

static int
viconsole_open(dev_t dev, int flags, struct proc *p)
{
	struct viconsole_softc *sc = viconsole_sc(dev);
	struct tty *tp;
	int err;

	if (sc == NULL)
		return ENXIO;
	tp = &sc->sc_tty;
	srw_enter(&tp->t_lock);		/* first-open setup vs a second opener */
	if (!(tp->t_state & TS_ISOPEN)) {
		/* sane terminal defaults come from tty_setup() */
		tp->t_cflag |= CLOCAL;
		ttyflush(tp, FREAD | FWRITE);
	}
	err = ttyopen(tp, p, flags);
	srw_exit(&tp->t_lock);
	return err;
}

static int
viconsole_close(dev_t dev, int flags, struct proc *p)
{
	struct viconsole_softc *sc = viconsole_sc(dev);

	if (sc == NULL)
		return ENXIO;
	return ttyclose(&sc->sc_tty, p);
}

static int
viconsole_read(dev_t dev, struct uio *uio, int ioflag)
{
	struct viconsole_softc *sc = viconsole_sc(dev);

	if (sc == NULL)
		return ENXIO;
	return ttread(&sc->sc_tty, uio, ioflag);
}

static int
viconsole_write(dev_t dev, struct uio *uio, int ioflag)
{
	struct viconsole_softc *sc = viconsole_sc(dev);
	int err;

	if (sc == NULL)
		return ENXIO;
	err = ttwrite(&sc->sc_tty, uio, ioflag);	/* starts tx via t_start */
	return err;
}

static int
viconsole_ioctl(dev_t dev, u_long cmd, void *data, int fflag, struct proc *p)
{
	struct viconsole_softc *sc = viconsole_sc(dev);

	if (sc == NULL)
		return ENXIO;
	return ttioctl(&sc->sc_tty, cmd, data, fflag, p);
}

static int
viconsole_poll(dev_t dev, int events, struct proc *p)
{
	struct viconsole_softc *sc = viconsole_sc(dev);

	if (sc == NULL)
		return ENXIO;
	return ttpoll(&sc->sc_tty, events, p);
}

static struct tty *
viconsole_tty(dev_t dev)
{
	struct viconsole_softc *sc = viconsole_sc(dev);

	return sc ? &sc->sc_tty : NULL;
}

static const struct cdevsw viconsole_cdevsw = {
	"viconsole", viconsole_open, viconsole_close, viconsole_read,
	viconsole_write, viconsole_ioctl, viconsole_poll, viconsole_tty,
	NULL
};

/* ---- attach ---- */

static int
viconsole_attach(struct device *self, struct fdt_attach_args *fa)
{
	struct viconsole_softc *sc = (struct viconsole_softc *)self;
	struct fdt_reg reg;
	vaddr_t base;
	int irq, type, unit;

	if (fdt_get_reg(fdt_node(fa->fa_node), 0, &reg))
		return -1;
	base = pmap_mapdev(reg.addr, reg.size);
	if (mmio_read32(base + VIRTIO_MAGIC) != 0x74726976 ||
	    mmio_read32(base + VIRTIO_DEVICE_ID) != 3)
		return -1;	/* empty slot or not a console: quiet */
	if (mmio_read32(base + VIRTIO_VERSION) != 2) {
		printf("viconsole: legacy transport, needs "
		    "-global virtio-mmio.force-legacy=false\n");
		return -1;
	}
	unit = self->dv_unit;
	if (unit < 0 || unit >= MAXVCONS || viconsole_units[unit]) {
		printf("viconsole: no free unit for %#llx\n",
		    (unsigned long long)reg.addr);
		return -1;
	}
	sc->sc_base = base;

	wr(sc, VIRTIO_STATUS, 0);
	wr(sc, VIRTIO_STATUS, ST_ACK);
	wr(sc, VIRTIO_STATUS, ST_ACK | ST_DRIVER);
	/* no console features: port 0 only, no multiplexer */
	wr(sc, VIRTIO_DRV_FEATURES_SEL, 0);
	wr(sc, VIRTIO_DRV_FEATURES, 0);
	wr(sc, VIRTIO_DRV_FEATURES_SEL, 1);
	wr(sc, VIRTIO_DRV_FEATURES, 1);	/* VERSION_1 */
	wr(sc, VIRTIO_STATUS, ST_ACK | ST_DRIVER | ST_FEATURES_OK);
	if (!(rd(sc, VIRTIO_STATUS) & ST_FEATURES_OK)) {
		printf("viconsole: features rejected\n");
		return -1;
	}

	/* queue 0: receive, queue 1: transmit */
	if (vq_setup(sc, &sc->sc_rxq, 0) || vq_setup(sc, &sc->sc_txq, 1)) {
		printf("viconsole: queue setup failed\n");
		return -1;
	}
	sc->sc_rx_pa = uvm_pages_alloc(5, UVM_ZERO);	/* 128 KiB */
	sc->sc_tx_pa = uvm_pages_alloc(6, UVM_ZERO);	/* 256 KiB */
	if (sc->sc_rx_pa == 0 || sc->sc_tx_pa == 0) {
		printf("viconsole: no DMA memory\n");
		return -1;
	}
	sc->sc_rx = (uint8_t *)PHYS_TO_DMAP(sc->sc_rx_pa);
	sc->sc_tx = (uint8_t *)PHYS_TO_DMAP(sc->sc_tx_pa);
	for (int i = 0; i < QSIZE; i++) {
		sc->sc_rxq.desc[i] = (struct vring_desc){
		    sc->sc_rx_pa + i * RXBSZ, RXBSZ, VRING_DESC_F_WRITE, 0 };
		sc->sc_txq.desc[i] = (struct vring_desc){
		    sc->sc_tx_pa + i * TXBSZ, 0, 0, 0 };
	}
	dcache_wb_poc((vaddr_t)sc->sc_rxq.desc, QSIZE *
	    sizeof(struct vring_desc));
	dcache_wb_poc((vaddr_t)sc->sc_txq.desc, QSIZE *
	    sizeof(struct vring_desc));

	snprintf(sc->sc_name, sizeof(sc->sc_name), "ttyV%d", unit);
	tty_init(&sc->sc_tty, sc->sc_name, viconsole_oproc);
	sc->sc_tty.t_sc = sc;
	sc->sc_tty.t_start = viconsole_start;
	sc->sc_tty.t_dev = makedev(CDEV_VCONS, unit);
	task_set(&sc->sc_txtask, viconsole_txtask, sc);
	mtx_init(&sc->sc_txmtx, IPL_TTY);

	/* every receive buffer to the device */
	for (int i = 0; i < QSIZE; i++)
		vq_post(&sc->sc_rxq, i);
	wr(sc, VIRTIO_STATUS, ST_ACK | ST_DRIVER | ST_FEATURES_OK |
	    ST_DRIVER_OK);
	dsb_sy();
	wr(sc, VIRTIO_QUEUE_NOTIFY, 0);

	irq = fdt_intr_decode(fa->fa_node, 0, &type);
	/* QEMU drives the line from isr!=0: level, whatever the DT says */
	type = IST_LEVEL;
	if (irq < 0 || intr_establish(irq, type, viconsole_intr, sc,
	    sc->sc_name) == NULL) {
		printf("viconsole%d: no interrupt\n", unit);
		return -1;
	}
	viconsole_units[unit] = sc;
	cdev_register(CDEV_VCONS, &viconsole_cdevsw);
	printf("viconsole%d at %#llx: virtio console device\n", unit,
	    (unsigned long long)reg.addr);
	return 0;
}

/* /dev/ttyV<n>, once /dev exists */
void
viconsole_mknodes(void)
{
	void make_node(const char *, enum vtype, mode_t, dev_t);
	char path[24];

	for (int u = 0; u < MAXVCONS; u++) {
		if (viconsole_units[u] == NULL)
			continue;
		snprintf(path, sizeof(path), "/dev/ttyV%d", u);
		make_node(path, VCHR, 0660, makedev(CDEV_VCONS, u));
	}
}

static const char *const viconsole_compat[] = { "virtio,mmio", NULL };
static const struct cfdriver viconsole_cd = {
	"vcon", viconsole_compat, sizeof(struct viconsole_softc),
	viconsole_attach, 0, 6, CD_DEFER | CD_QUIET
};
DRIVER(viconsole_cd);
