/*
 * virtio entropy device (device 4) over virtio-mmio (version 2 /
 * "modern"), for QEMU: virng0.  Buffers are posted to the single
 * request queue; every completed buffer is fresh host entropy and is
 * mixed into the kernel ChaCha20 state via rnd_add_entropy().
 *
 * QEMU's virtio-rng fills each posted buffer promptly, so completions
 * arrive in bursts on the interrupt; all buffers finished in one
 * interrupt are concatenated into a staging buffer and folded in with
 * a single rekey.  If the device has no interrupt line the same drain
 * runs from a once-a-second timeout instead.
 */
#include <sys/systm.h>
#include <sys/malloc.h>
#include <sys/device.h>
#include <sys/timeout.h>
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

#define QSIZE		8		/* QEMU's virtio-rng queue holds 8 */
#define BUFSZ		256		/* per request buffer */
#define STAGESZ		4096		/* per-interrupt entropy batch */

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

struct virng {
	struct device	 sc_dev;
	vaddr_t		 sc_base;
	paddr_t		 sc_ring_pa;
	struct vring_desc	*desc;
	struct vring_avail	*avail;
	struct vring_used	*used;
	paddr_t		 sc_buf_pa;	/* QSIZE * BUFSZ */
	uint8_t		*buf;
	uint16_t	 used_seen;
	uint16_t	 avail_next;
	struct timeout	 sc_tmo;	/* fallback when there is no IRQ */
	uint8_t		 sc_stage[STAGESZ];
	size_t		 sc_stagelen;
	unsigned long	 sc_bytes;
	int		 sc_intr;
	int		 sc_reported;
};

static inline uint32_t
rd(struct virng *sc, uint32_t r)
{
	return mmio_read32(sc->sc_base + r);
}

static inline void
wr(struct virng *sc, uint32_t r, uint32_t v)
{
	mmio_write32(sc->sc_base + r, v);
}

void	rnd_add_entropy(const void *, size_t);

/* drain the used ring: fold completed buffers into the kernel state */
static void
virng_drain(struct virng *sc)
{
	int posted = 0;

	for (;;) {
		struct vring_used_elem *e;
		uint32_t id, len;

		/* the device updates the used ring behind our back: drop
		 * the lines before every read or the cached copies never
		 * change */
		dcache_inv_poc((vaddr_t)&sc->used->idx, 8);
		if (*(volatile uint16_t *)&sc->used->idx == sc->used_seen)
			break;
		dmb_sy();
		e = &sc->used->ring[sc->used_seen % QSIZE];
		dcache_inv_poc((vaddr_t)e, sizeof(*e));
		id = e->id;
		len = e->len;
		sc->used_seen++;
		if (id < QSIZE && len <= BUFSZ) {
			uint8_t *b = sc->buf + id * BUFSZ;
			size_t n = MIN(len, STAGESZ - sc->sc_stagelen);

			dcache_inv_poc((vaddr_t)b, BUFSZ);
			if (n > 0) {
				memcpy(sc->sc_stage + sc->sc_stagelen, b, n);
				sc->sc_stagelen += n;
				sc->sc_bytes += len;
			}
			/* hand the buffer back to the device */
			sc->desc[id].len = BUFSZ;
			sc->desc[id].flags = VRING_DESC_F_WRITE;
			dcache_wb_poc((vaddr_t)&sc->desc[id],
			    sizeof(struct vring_desc));
			sc->avail->ring[sc->avail_next % QSIZE] = (uint16_t)id;
			sc->avail_next++;
			dmb_sy();
			sc->avail->idx = sc->avail_next;
			posted = 1;
		}
	}
	if (!sc->sc_reported && sc->sc_bytes >= (1UL << 20)) {
		sc->sc_reported = 1;
		printf("virng: %lu bytes of host entropy mixed in\n",
		    sc->sc_bytes);
	}
	if (sc->sc_stagelen >= 128) {
		/* fold in what accumulated; one rekey per drain */
		rnd_add_entropy(sc->sc_stage, sc->sc_stagelen);
		sc->sc_stagelen = 0;
	}
	if (posted) {
		dcache_wb_poc((vaddr_t)sc->avail, sizeof(*sc->avail));
		dsb_sy();
		wr(sc, VIRTIO_QUEUE_NOTIFY, 0);
	}
}

static int
virng_intr(void *arg, struct trapframe *tf)
{
	struct virng *sc = arg;
	uint32_t st;

	/* same lost-wakeup guard as viconsole: drain till status is 0 */
	while ((st = rd(sc, VIRTIO_INT_STATUS)) != 0) {
		wr(sc, VIRTIO_INT_ACK, st);
		if (st & 1)
			virng_drain(sc);
	}
	return 1;
}

static void
virng_poll(void *arg)
{
	struct virng *sc = arg;

	virng_drain(sc);
	timeout_add_sec(&sc->sc_tmo, 1);
}

static int
virng_attach(struct device *self, struct fdt_attach_args *fa)
{
	struct virng *sc = (struct virng *)self;
	struct fdt_reg reg;
	vaddr_t base;
	uint8_t *ring;
	int irq, type;

	if (fdt_get_reg(fdt_node(fa->fa_node), 0, &reg))
		return -1;
	base = pmap_mapdev(reg.addr, reg.size);
	if (mmio_read32(base + VIRTIO_MAGIC) != 0x74726976 ||
	    mmio_read32(base + VIRTIO_DEVICE_ID) != 4)
		return -1;	/* empty slot or not an RNG: quiet */
	if (mmio_read32(base + VIRTIO_VERSION) != 2) {
		printf("virng: legacy transport, needs "
		    "-global virtio-mmio.force-legacy=false\n");
		return -1;
	}
	sc->sc_base = base;

	wr(sc, VIRTIO_STATUS, 0);
	wr(sc, VIRTIO_STATUS, ST_ACK);
	wr(sc, VIRTIO_STATUS, ST_ACK | ST_DRIVER);
	/* the entropy device has no feature bits */
	wr(sc, VIRTIO_DRV_FEATURES_SEL, 0);
	wr(sc, VIRTIO_DRV_FEATURES, 0);
	wr(sc, VIRTIO_DRV_FEATURES_SEL, 1);
	wr(sc, VIRTIO_DRV_FEATURES, 1);	/* VERSION_1 */
	wr(sc, VIRTIO_STATUS, ST_ACK | ST_DRIVER | ST_FEATURES_OK);
	if (!(rd(sc, VIRTIO_STATUS) & ST_FEATURES_OK)) {
		printf("virng: features rejected\n");
		return -1;
	}

	/* queue 0: request queue; desc @0, avail @2048, used @4096 */
	sc->sc_ring_pa = uvm_pages_alloc(2, UVM_ZERO);
	if (sc->sc_ring_pa == 0)
		return -1;
	ring = (uint8_t *)PHYS_TO_DMAP(sc->sc_ring_pa);
	sc->desc = (struct vring_desc *)ring;
	sc->avail = (struct vring_avail *)(ring + 2048);
	sc->used = (struct vring_used *)(ring + 4096);
	sc->sc_buf_pa = uvm_pages_alloc(1, UVM_ZERO);	/* 8 KiB */
	if (sc->sc_buf_pa == 0)
		return -1;
	sc->buf = (uint8_t *)PHYS_TO_DMAP(sc->sc_buf_pa);
	for (int i = 0; i < QSIZE; i++)
		sc->desc[i] = (struct vring_desc){ sc->sc_buf_pa + i * BUFSZ,
		    BUFSZ, VRING_DESC_F_WRITE, 0 };
	dcache_wb_poc((vaddr_t)ring, 8192);

	wr(sc, VIRTIO_QUEUE_SEL, 0);
	if (rd(sc, VIRTIO_QUEUE_NUM_MAX) < QSIZE) {
		printf("virng: queue too small\n");
		return -1;
	}
	wr(sc, VIRTIO_QUEUE_NUM, QSIZE);
	wr(sc, VIRTIO_QUEUE_DESC_LO, (uint32_t)sc->sc_ring_pa);
	wr(sc, VIRTIO_QUEUE_DESC_HI, (uint32_t)(sc->sc_ring_pa >> 32));
	wr(sc, VIRTIO_QUEUE_AVAIL_LO, (uint32_t)(sc->sc_ring_pa + 2048));
	wr(sc, VIRTIO_QUEUE_AVAIL_HI,
	    (uint32_t)((sc->sc_ring_pa + 2048) >> 32));
	wr(sc, VIRTIO_QUEUE_USED_LO, (uint32_t)(sc->sc_ring_pa + 4096));
	wr(sc, VIRTIO_QUEUE_USED_HI,
	    (uint32_t)((sc->sc_ring_pa + 4096) >> 32));
	wr(sc, VIRTIO_QUEUE_READY, 1);
	wr(sc, VIRTIO_STATUS, ST_ACK | ST_DRIVER | ST_FEATURES_OK |
	    ST_DRIVER_OK);

	/* all buffers to the device */
	for (int i = 0; i < QSIZE; i++) {
		sc->avail->ring[i] = (uint16_t)i;
		sc->avail_next++;
	}
	sc->avail->idx = sc->avail_next;
	dcache_wb_poc((vaddr_t)sc->avail, sizeof(*sc->avail));
	dsb_sy();
	wr(sc, VIRTIO_QUEUE_NOTIFY, 0);

	irq = fdt_intr_decode(fa->fa_node, 0, &type);
	/* QEMU drives the line from isr!=0: level, whatever the DT says */
	type = IST_LEVEL;
	if (irq >= 0)
		sc->sc_intr = intr_establish(irq, type, virng_intr, sc,
		    "virng") != NULL;
	if (!sc->sc_intr) {
		/* no IRQ (or establishment failed): poll once a second */
		timeout_set(&sc->sc_tmo, virng_poll, sc);
		timeout_add_sec(&sc->sc_tmo, 1);
	}
	printf("virng at %#llx: virtio entropy device\n",
	    (unsigned long long)reg.addr);
	return 0;
}

static const char *const virng_compat[] = { "virtio,mmio", NULL };
static const struct cfdriver virng_cd = {
	"vrng", virng_compat, sizeof(struct virng), virng_attach, 0, 6,
	CD_DEFER | CD_QUIET
};
DRIVER(virng_cd);
