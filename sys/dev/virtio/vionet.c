/*
 * virtio network device over virtio-mmio (version 2 / "modern"), for
 * QEMU: vio0.  Flat 2 KiB buffers copied to and from mbufs, the same
 * shape as the USB Ethernet glue, so both test the stack the same way.
 *
 * Receive runs in the interrupt handler: copy each frame into an mbuf
 * (M_DONTWAIT) and hand the list to if_input(), which only queues it
 * for the softnet task.  Transmit runs from the ifq start routine,
 * which reclaims finished descriptors itself; the completion interrupt
 * only restarts a queue that ran out of descriptors.
 */
#include <sys/net_compat.h>
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/malloc.h>
#include <sys/device.h>
#include <sys/mbuf.h>
#include <sys/socket.h>
#include <sys/sockio.h>
#include <sys/timeout.h>
#include <machine/cpufunc.h>
#include <machine/pmap.h>
#include <machine/intr.h>
#include <dev/ofw/fdt.h>
#include <dev/ofw/openfirm.h>
#include <uvm/uvm_page.h>

#include <net/if.h>
#include <net/if_var.h>
#include <net/if_media.h>
#include <netinet/in.h>
#include <netinet/if_ether.h>
#include <net/bpf.h>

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
#define VIRTIO_CONFIG		0x100

#define ST_ACK		1
#define ST_DRIVER	2
#define ST_DRIVER_OK	4
#define ST_FEATURES_OK	8

#define F_NET_MAC	5		/* feature bits */
#define F_NET_STATUS	16

#define QSIZE		256
#define BUFSZ		2048
#define HDRLEN		12		/* virtio_net_hdr, VERSION_1 */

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

/* one virtqueue in a 16 KiB ring page block: desc @0 (QSIZE*16 bytes),
 * avail @RING_AVAIL, used @RING_USED; both get a 4 KiB slot */
#define RING_AVAIL	(QSIZE * 16)
#define RING_USED	(RING_AVAIL + 4096)
#define RING_SIZE	16384

struct vq {
	int			 idx;
	paddr_t			 ring_pa;
	struct vring_desc	*desc;
	struct vring_avail	*avail;
	struct vring_used	*used;
	uint8_t			*buf;		/* QSIZE * BUFSZ */
	paddr_t			 buf_pa;
	uint16_t		 used_seen;
	uint16_t		 avail_next;	/* our copy of avail->idx */
	unsigned int		 inflight;
};

struct vionet_softc {
	struct device	 sc_dev;
	struct arpcom	 sc_ac;
	vaddr_t		 sc_base;
	struct vq	 sc_rxq, sc_txq;
	struct mutex	 sc_rxmtx;
	struct timeout	 sc_rxto;
	unsigned long	 sc_rxdrop;
};

static inline uint32_t
rd(struct vionet_softc *sc, uint32_t r)
{
	return mmio_read32(sc->sc_base + r);
}

static inline void
wr(struct vionet_softc *sc, uint32_t r, uint32_t v)
{
	mmio_write32(sc->sc_base + r, v);
}

static int
vq_setup(struct vionet_softc *sc, struct vq *q, int idx)
{
	uint8_t *ring;

	q->idx = idx;
	q->ring_pa = uvm_pages_alloc(2, UVM_ZERO);		/* 16 KiB */
	q->buf_pa = uvm_pages_alloc(7, UVM_ZERO);		/* 512 KiB */
	if (q->ring_pa == 0 || q->buf_pa == 0)
		return ENOMEM;
	ring = (uint8_t *)PHYS_TO_DMAP(q->ring_pa);
	q->desc = (struct vring_desc *)ring;
	q->avail = (struct vring_avail *)(ring + RING_AVAIL);
	q->used = (struct vring_used *)(ring + RING_USED);
	q->buf = (uint8_t *)PHYS_TO_DMAP(q->buf_pa);
	for (int i = 0; i < QSIZE; i++)
		q->desc[i] = (struct vring_desc){ q->buf_pa + i * BUFSZ, BUFSZ,
		    idx == 0 ? VRING_DESC_F_WRITE : 0, 0 };
	dcache_wb_poc((vaddr_t)ring, RING_SIZE);

	wr(sc, VIRTIO_QUEUE_SEL, idx);
	if (rd(sc, VIRTIO_QUEUE_NUM_MAX) < QSIZE)
		return EINVAL;
	wr(sc, VIRTIO_QUEUE_NUM, QSIZE);
	wr(sc, VIRTIO_QUEUE_DESC_LO, (uint32_t)q->ring_pa);
	wr(sc, VIRTIO_QUEUE_DESC_HI, (uint32_t)(q->ring_pa >> 32));
	wr(sc, VIRTIO_QUEUE_AVAIL_LO, (uint32_t)(q->ring_pa + RING_AVAIL));
	wr(sc, VIRTIO_QUEUE_AVAIL_HI,
	    (uint32_t)((q->ring_pa + RING_AVAIL) >> 32));
	wr(sc, VIRTIO_QUEUE_USED_LO, (uint32_t)(q->ring_pa + RING_USED));
	wr(sc, VIRTIO_QUEUE_USED_HI,
	    (uint32_t)((q->ring_pa + RING_USED) >> 32));
	wr(sc, VIRTIO_QUEUE_READY, 1);
	return 0;
}

/* post descriptor i to the device (made visible by the caller's flush) */
static void
vq_post(struct vq *q, int i)
{
	q->avail->ring[q->avail_next % QSIZE] = (uint16_t)i;
	q->avail_next++;
	dmb_sy();
	q->avail->idx = q->avail_next;
	q->inflight++;
}

/* make the avail ring visible to the device */
static void
vq_avail_flush(struct vq *q)
{
	dcache_wb_poc((vaddr_t)q->avail, sizeof(*q->avail));
}

static void
vionet_rxeof(struct vionet_softc *sc)
{
	struct ifnet *ifp = &sc->sc_ac.ac_if;
	struct vq *q = &sc->sc_rxq;
	struct mbuf_list ml = MBUF_LIST_INITIALIZER();
	unsigned int posted = 0;

	mtx_enter(&sc->sc_rxmtx);
	for (;;) {
		struct vring_used_elem *e;
		struct mbuf *m;
		uint32_t id, len;

		/* the device updates the used ring behind our back: drop the
		 * lines before every read or the cached copies never change */
		dcache_inv_poc((vaddr_t)&q->used->idx, 8);
		if (*(volatile uint16_t *)&q->used->idx == q->used_seen)
			break;
		dmb_sy();
		e = &q->used->ring[q->used_seen % QSIZE];
		dcache_inv_poc((vaddr_t)e, sizeof(*e));
		id = e->id;
		len = e->len;
		q->used_seen++;
		q->inflight--;
		if (id < QSIZE && len > HDRLEN && len <= BUFSZ) {
			len -= HDRLEN;
			dcache_inv_poc((vaddr_t)(q->buf + id * BUFSZ), BUFSZ);
			m = m_devget(q->buf + id * BUFSZ + HDRLEN, len,
			    ETHER_ALIGN);
			if (m != NULL)
				ml_enqueue(&ml, m);
			else
				sc->sc_rxdrop++;
		}
		if (id < QSIZE) {
			vq_post(q, id);
			posted = 1;
		}
	}
	mtx_leave(&sc->sc_rxmtx);
	vq_avail_flush(q);
	if (posted) {
		dsb_sy();
		wr(sc, VIRTIO_QUEUE_NOTIFY, 0);
	}
	if (!ml_empty(&ml))
		if_input(ifp, &ml);
}

/* once a tick: drain whatever the interrupt left behind.  Runs in
 * the softclock thread (giant lock held), so it may take the rx mutex
 * and queue to softnet just like the interrupt handler does. */
static void
vionet_rxtmo(void *arg)
{
	struct vionet_softc *sc = arg;
	struct ifnet *ifp = &sc->sc_ac.ac_if;

	timeout_add_msec(&sc->sc_rxto, 10);
	if (ifp->if_flags & IFF_RUNNING)
		vionet_rxeof(sc);
}

/* finished transmit descriptors back to the free pool; start routine
 * only.  Returns how many completions were consumed. */
static unsigned int
vionet_txeof(struct vionet_softc *sc)
{
	struct vq *q = &sc->sc_txq;
	unsigned int n = 0;

	for (;;) {
		dcache_inv_poc((vaddr_t)&q->used->idx, 8);
		if (*(volatile uint16_t *)&q->used->idx == q->used_seen)
			break;
		q->used_seen++;
		q->inflight--;
		n++;
	}
	return n;
}

static void
vionet_start(struct ifqueue *ifq)
{
	struct ifnet *ifp = ifq->ifq_if;
	struct vionet_softc *sc = ifp->if_softc;
	struct vq *q = &sc->sc_txq;
	struct mbuf *m;
	int sent = 0;

	unsigned int done = vionet_txeof(sc);
	for (;;) {
		int slot;
		uint8_t *b;

		if (q->inflight >= QSIZE) {
			unsigned int d = vionet_txeof(sc);
			done += d;
			/* completions raced in: room again, keep sending */
			if (d)
				continue;
			ifq_set_oactive(ifq);
			break;
		}
		m = ifq_dequeue(ifq);
		if (m == NULL)
			break;
		/* descriptors complete in order: the next free slot */
		slot = q->avail_next % QSIZE;
		b = q->buf + slot * BUFSZ;
		if (m->m_pkthdr.len > BUFSZ - HDRLEN) {
			m_freem(m);
			ifp->if_oerrors++;
			continue;
		}
		memset(b, 0, HDRLEN);
		m_copydata(m, 0, m->m_pkthdr.len, b + HDRLEN);
		if (ifp->if_bpf)
			bpf_mtap_ether(ifp->if_bpf, m, BPF_DIRECTION_OUT);
		q->desc[slot].len = HDRLEN + m->m_pkthdr.len;
		q->desc[slot].flags = 0;
		/* the device reads the frame and the descriptor */
		dcache_wb_poc((vaddr_t)b, q->desc[slot].len);
		dcache_wb_poc((vaddr_t)&q->desc[slot],
		    sizeof(struct vring_desc));
		m_freem(m);
		vq_post(q, slot);
		sent = 1;
	}
	/* one writeback covers all posted avail indices */
	if (sent || done)
		vq_avail_flush(q);
	if (sent) {
		dsb_sy();
		wr(sc, VIRTIO_QUEUE_NOTIFY, 1);
	}
}

static int
vionet_intr(void *arg, struct trapframe *tf)
{
	struct vionet_softc *sc = arg;
	struct ifnet *ifp = &sc->sc_ac.ac_if;
	uint32_t st = rd(sc, VIRTIO_INT_STATUS);

	wr(sc, VIRTIO_INT_ACK, st);
	if (ifp->if_flags & IFF_RUNNING) {
		vionet_rxeof(sc);
		if (ifq_is_oactive(&ifp->if_snd))
			ifq_restart(&ifp->if_snd);
	}
	return 1;
}

static int
vionet_ioctl(struct ifnet *ifp, u_long cmd, caddr_t data)
{
	struct vionet_softc *sc = ifp->if_softc;
	int error = 0;

	switch (cmd) {
	case SIOCSIFADDR:
		ifp->if_flags |= IFF_UP;
		/* FALLTHROUGH */
	case SIOCSIFFLAGS:
		if (ifp->if_flags & IFF_UP)
			ifp->if_flags |= IFF_RUNNING;
		else
			ifp->if_flags &= ~IFF_RUNNING;
		break;
	case SIOCGIFMEDIA:
	case SIOCSIFMEDIA:
		error = ENOTTY;
		break;
	default:
		error = ether_ioctl(ifp, &sc->sc_ac, cmd, data);
	}
	if (error == ENETRESET)
		error = 0;	/* no multicast filter: we get everything */
	return error;
}

static int
vionet_attach(struct device *self, struct fdt_attach_args *fa)
{
	struct vionet_softc *sc = (struct vionet_softc *)self;
	struct ifnet *ifp = &sc->sc_ac.ac_if;
	struct fdt_reg reg;
	vaddr_t base;
	uint32_t feat_lo, feat_hi;
	int irq, type;

	if (fdt_get_reg(fdt_node(fa->fa_node), 0, &reg))
		return -1;
	base = pmap_mapdev(reg.addr, reg.size);
	if (mmio_read32(base + VIRTIO_MAGIC) != 0x74726976 ||
	    mmio_read32(base + VIRTIO_DEVICE_ID) != 1)
		return -1;	/* empty slot or not a network device: quiet */
	if (mmio_read32(base + VIRTIO_VERSION) != 2) {
		printf("vionet: legacy transport, needs "
		    "-global virtio-mmio.force-legacy=false\n");
		return -1;
	}
	sc->sc_base = base;
	mtx_init(&sc->sc_rxmtx, IPL_NET);
	timeout_set_proc(&sc->sc_rxto, vionet_rxtmo, sc);

	wr(sc, VIRTIO_STATUS, 0);
	wr(sc, VIRTIO_STATUS, ST_ACK);
	wr(sc, VIRTIO_STATUS, ST_ACK | ST_DRIVER);
	wr(sc, VIRTIO_DEV_FEATURES_SEL, 0);
	feat_lo = rd(sc, VIRTIO_DEV_FEATURES);
	wr(sc, VIRTIO_DEV_FEATURES_SEL, 1);
	feat_hi = rd(sc, VIRTIO_DEV_FEATURES);
	wr(sc, VIRTIO_DRV_FEATURES_SEL, 0);
	/* EVENT_IDX stays off: we don't do irq coalescing, and the tick
	 * poll below covers any completion an interrupt misses. */
	wr(sc, VIRTIO_DRV_FEATURES, feat_lo & (1U << F_NET_MAC));
	wr(sc, VIRTIO_DRV_FEATURES_SEL, 1);
	wr(sc, VIRTIO_DRV_FEATURES, feat_hi & 1);	/* VERSION_1 */
	wr(sc, VIRTIO_STATUS, ST_ACK | ST_DRIVER | ST_FEATURES_OK);
	if (!(rd(sc, VIRTIO_STATUS) & ST_FEATURES_OK)) {
		printf("vionet: features rejected\n");
		return -1;
	}
	printf("vio%d: features lo %#x hi %#x q0max %u q1max %u\n",
	    self->dv_unit, feat_lo, feat_hi,
	    ({ wr(sc, VIRTIO_QUEUE_SEL, 0);
	       rd(sc, VIRTIO_QUEUE_NUM_MAX); }),
	    ({ wr(sc, VIRTIO_QUEUE_SEL, 1);
	       rd(sc, VIRTIO_QUEUE_NUM_MAX); }));
	if (vq_setup(sc, &sc->sc_rxq, 0) || vq_setup(sc, &sc->sc_txq, 1)) {
		printf("vionet: queue setup failed\n");
		return -1;
	}
	if (feat_lo & (1U << F_NET_MAC)) {
		for (int i = 0; i < ETHER_ADDR_LEN; i++)
			sc->sc_ac.ac_enaddr[i] = mmio_read8(base +
			    VIRTIO_CONFIG + i);
	} else {
		sc->sc_ac.ac_enaddr[0] = 0x02;		/* locally administered */
		arc4random_buf(sc->sc_ac.ac_enaddr + 1, ETHER_ADDR_LEN - 1);
	}

	/* every receive buffer to the device */
	for (int i = 0; i < QSIZE; i++)
		vq_post(&sc->sc_rxq, i);
	vq_avail_flush(&sc->sc_rxq);
	wr(sc, VIRTIO_STATUS, ST_ACK | ST_DRIVER | ST_FEATURES_OK |
	    ST_DRIVER_OK);
	dsb_sy();
	wr(sc, VIRTIO_QUEUE_NOTIFY, 0);

	snprintf(ifp->if_xname, sizeof(ifp->if_xname), "vio%d", self->dv_unit);
	ifp->if_softc = sc;
	ifp->if_flags = IFF_BROADCAST | IFF_SIMPLEX | IFF_MULTICAST;
	ifp->if_xflags = IFXF_MPSAFE;
	ifp->if_qstart = vionet_start;
	ifp->if_ioctl = vionet_ioctl;
	ifp->if_hardmtu = ETHERMTU;
	ifq_init_maxlen(&ifp->if_snd, QSIZE);

	srw_enter(&ifnet_lock);		/* interface configuration */
	if_attach(ifp);
	ether_ifattach(ifp);
	ifp->if_link_state = LINK_STATE_FULL_DUPLEX;
	srw_exit(&ifnet_lock);

	irq = fdt_intr_decode(fa->fa_node, 0, &type);
	/* QEMU drives the line from isr!=0: level, whatever the DT says */
	type = IST_LEVEL;
	if (irq < 0 || intr_establish(irq, type, vionet_intr, sc,
	    ifp->if_xname) == NULL) {
		printf("vionet: no interrupt\n");
		return -1;
	}
	timeout_add_msec(&sc->sc_rxto, 10);
	printf("%s at %#llx: virtio network device, address %s\n",
	    ifp->if_xname, (unsigned long long)reg.addr,
	    ether_sprintf(sc->sc_ac.ac_enaddr));
	return 0;
}

static const char *const vionet_compat[] = { "virtio,mmio", NULL };
static const struct cfdriver vionet_cd = {
	"vio", vionet_compat, sizeof(struct vionet_softc), vionet_attach, 0, 6,
	CD_DEFER | CD_QUIET
};
DRIVER(vionet_cd);
