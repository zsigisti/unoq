/*
 * virtio block device over virtio-mmio (version 2 / "modern"), for
 * QEMU.  One virtqueue, one request at a time, completion by polling
 * the used ring: simple and plenty fast for development.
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
#define VIRTIO_CONFIG		0x100

#define ST_ACK		1
#define ST_DRIVER	2
#define ST_DRIVER_OK	4
#define ST_FEATURES_OK	8
#define ST_FAILED	128

#define F_VERSION_1	32		/* feature bit */
#define F_BLK_RO	5
#define F_BLK_DISCARD	13
#define CFG_MAX_DISCARD	36		/* sectors in one request */

#define QSIZE		16

struct vring_desc {
	uint64_t addr;
	uint32_t len;
	uint16_t flags;
	uint16_t next;
};
#define VRING_DESC_F_NEXT	1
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

struct blk_req {
	uint32_t type;		/* 0 read, 1 write, 11 discard */
	uint32_t reserved;
	uint64_t sector;
};

struct vioblk {
	struct disk	 dk;
	vaddr_t		 base;
	paddr_t		 ring_pa;
	struct vring_desc  *desc;
	struct vring_avail *avail;
	struct vring_used  *used;
	struct blk_req	*req;
	uint8_t		*status;
	uint8_t		*bounce;	/* DMA buffer for one transfer */
	paddr_t		 bounce_pa;
	size_t		 bounce_size;
	uint16_t	 used_seen;
	int		 ro;
	uint32_t	 discard;	/* sectors at most; 0: can't */
};

static inline uint32_t rd(struct vioblk *sc, uint32_t r) { return mmio_read32(sc->base + r); }
static inline void wr(struct vioblk *sc, uint32_t r, uint32_t v) { mmio_write32(sc->base + r, v); }

/* One request; the data is in the bounce buffer, or will be.  0 if it worked. */
static int
vioblk_request(struct vioblk *sc, uint32_t type, uint64_t sector, uint32_t len)
{
	int writing = type != 0;

	sc->req->type = type;
	sc->req->reserved = 0;
	sc->req->sector = sector;
	*sc->status = 0xff;
	if (writing)
		dcache_wb_poc((vaddr_t)sc->bounce, len);

	paddr_t rpa = sc->ring_pa + 2048;	/* req + status live there */
	sc->desc[0] = (struct vring_desc){ rpa, sizeof(struct blk_req),
	    VRING_DESC_F_NEXT, 1 };
	sc->desc[1] = (struct vring_desc){ sc->bounce_pa, len,
	    VRING_DESC_F_NEXT | (writing ? 0 : VRING_DESC_F_WRITE), 2 };
	sc->desc[2] = (struct vring_desc){ rpa + 64, 1, VRING_DESC_F_WRITE, 0 };
	sc->avail->ring[sc->avail->idx % QSIZE] = 0;
	dmb_sy();
	sc->avail->idx++;
	dsb_sy();
	/* the device reads the whole ring page and the bounce buffer */
	dcache_wb_poc((vaddr_t)sc->desc, PAGE_SIZE);
	wr(sc, VIRTIO_QUEUE_NOTIFY, 0);

	/*
	 * Poll the used ring until the device is done.  Never give up on a
	 * request in flight: the next one would reuse its descriptors and
	 * bounce buffer, and every later completion would be matched to the
	 * wrong request (reads returning other blocks' data).  A loaded host
	 * can take seconds; only a device silent for a minute is fatal.
	 */
	for (int us = 0;; us++) {
		/* the device writes used->idx behind our back: drop the
		 * line before every poll or the cached copy never changes */
		dcache_inv_poc((vaddr_t)sc->used, 64);
		if (*(volatile uint16_t *)&sc->used->idx != sc->used_seen)
			break;
		if (us > 1000)
			delay(1);
		else
			__asm volatile("yield");
		if (us == 5000000)
			printf("vioblk: request for block %lld slow (5 s)\n",
			    (long long)sc->req->sector);
		if (us == 60000000)
			panic("vioblk: device stopped responding");
	}
	sc->used_seen++;
	wr(sc, VIRTIO_INT_ACK, rd(sc, VIRTIO_INT_STATUS));
	dmb_sy();
	dcache_inv_poc((vaddr_t)sc->status, 64);
	return *sc->status;
}

/* Sectors nobody needs any more. */
static int
vioblk_discard(struct disk *dk, uint64_t sec, uint64_t n)
{
	struct vioblk *sc = dk->dk_softc;
	struct { uint64_t sector; uint32_t n, flags; } *d = (void *)sc->bounce;

	if (sc->discard == 0 || sc->ro)
		return EOPNOTSUPP;
	while (n > 0) {
		uint32_t k = (uint32_t)MIN(n, sc->discard);

		d->sector = sec;
		d->n = k;
		d->flags = 0;
		if (vioblk_request(sc, 11, 0, sizeof(*d)) != 0)
			return EIO;
		sec += k;
		n -= k;
	}
	return 0;
}

static void
vioblk_strategy(struct disk *dk, struct buf *bp)
{
	struct vioblk *sc = dk->dk_softc;
	int writing = !(bp->b_flags & B_READ);
	size_t len = bp->b_bcount, off = 0;

	if (writing)
		buf_dirty(bp, &off, &len);	/* only what changed */
	if (writing && sc->ro) {
		bp->b_error = EROFS;
		BUF_SET(bp, B_ERROR);
		biodone(bp);
		return;
	}
	if (len > sc->bounce_size) {
		bp->b_error = EINVAL;
		BUF_SET(bp, B_ERROR);
		biodone(bp);
		return;
	}
	if (writing)
		memcpy(sc->bounce, (char *)bp->b_data + off, len);
	if (vioblk_request(sc, writing, bp->b_rawblkno + off / 512,
	    (uint32_t)len) != 0) {
		bp->b_error = EIO;
		BUF_SET(bp, B_ERROR);
	} else {
		if (!writing) {
			dcache_inv_poc((vaddr_t)sc->bounce, len);
			memcpy(bp->b_data, sc->bounce, len);
		}
		bp->b_resid = 0;
	}
	biodone(bp);
}

static int
vioblk_attach(struct device *self, struct fdt_attach_args *fa)
{
	struct fdt_reg reg;
	struct vioblk *sc;
	vaddr_t base;
	uint32_t feat_hi, feat_lo;

	if (fdt_get_reg(fdt_node(fa->fa_node), 0, &reg))
		return -1;
	base = pmap_mapdev(reg.addr, reg.size);
	if (mmio_read32(base + VIRTIO_MAGIC) != 0x74726976 ||
	    mmio_read32(base + VIRTIO_DEVICE_ID) != 2)
		return -1;	/* empty slot or not a block device: quiet */
	if (mmio_read32(base + VIRTIO_VERSION) != 2) {
		printf("virtio-blk: legacy transport, needs "
		    "-global virtio-mmio.force-legacy=false\n");
		return -1;
	}
	sc = malloc(sizeof(*sc), M_DEVBUF, M_WAITOK | M_ZERO);
	sc->base = base;

	wr(sc, VIRTIO_STATUS, 0);
	wr(sc, VIRTIO_STATUS, ST_ACK);
	wr(sc, VIRTIO_STATUS, ST_ACK | ST_DRIVER);
	wr(sc, VIRTIO_DEV_FEATURES_SEL, 0);
	feat_lo = rd(sc, VIRTIO_DEV_FEATURES);
	wr(sc, VIRTIO_DEV_FEATURES_SEL, 1);
	feat_hi = rd(sc, VIRTIO_DEV_FEATURES);
	sc->ro = (feat_lo >> F_BLK_RO) & 1;
	wr(sc, VIRTIO_DRV_FEATURES_SEL, 0);
	wr(sc, VIRTIO_DRV_FEATURES, feat_lo & (1U << F_BLK_RO |
	    1U << F_BLK_DISCARD));
	wr(sc, VIRTIO_DRV_FEATURES_SEL, 1);
	wr(sc, VIRTIO_DRV_FEATURES, feat_hi & 1);	/* VERSION_1 */
	wr(sc, VIRTIO_STATUS, ST_ACK | ST_DRIVER | ST_FEATURES_OK);
	if (!(rd(sc, VIRTIO_STATUS) & ST_FEATURES_OK)) {
		printf("virtio-blk: features rejected\n");
		return -1;
	}

	/* queue 0: desc @0, avail @256, used @1024, req/status @2048 */
	sc->ring_pa = uvm_page_alloc_pa(UVM_ZERO);
	uint8_t *ring = (uint8_t *)PHYS_TO_DMAP(sc->ring_pa);
	sc->desc = (struct vring_desc *)ring;
	sc->avail = (struct vring_avail *)(ring + 256);
	sc->used = (struct vring_used *)(ring + 1024);
	sc->req = (struct blk_req *)(ring + 2048);
	sc->status = ring + 2048 + 64;
	sc->bounce_size = 64 * 1024;
	sc->bounce_pa = uvm_pages_alloc(4, UVM_ZERO);	/* 64 KiB */
	sc->bounce = (uint8_t *)PHYS_TO_DMAP(sc->bounce_pa);

	wr(sc, VIRTIO_QUEUE_SEL, 0);
	if (rd(sc, VIRTIO_QUEUE_NUM_MAX) < QSIZE) {
		printf("virtio-blk: queue too small\n");
		return -1;
	}
	wr(sc, VIRTIO_QUEUE_NUM, QSIZE);
	wr(sc, VIRTIO_QUEUE_DESC_LO, (uint32_t)sc->ring_pa);
	wr(sc, VIRTIO_QUEUE_DESC_HI, (uint32_t)(sc->ring_pa >> 32));
	wr(sc, VIRTIO_QUEUE_AVAIL_LO, (uint32_t)(sc->ring_pa + 256));
	wr(sc, VIRTIO_QUEUE_AVAIL_HI, (uint32_t)((sc->ring_pa + 256) >> 32));
	wr(sc, VIRTIO_QUEUE_USED_LO, (uint32_t)(sc->ring_pa + 1024));
	wr(sc, VIRTIO_QUEUE_USED_HI, (uint32_t)((sc->ring_pa + 1024) >> 32));
	wr(sc, VIRTIO_QUEUE_READY, 1);
	wr(sc, VIRTIO_STATUS, ST_ACK | ST_DRIVER | ST_FEATURES_OK |
	    ST_DRIVER_OK);

	uint64_t cap = (uint64_t)rd(sc, VIRTIO_CONFIG) |
	    ((uint64_t)rd(sc, VIRTIO_CONFIG + 4) << 32);
	printf("vioblk at %#llx: virtio block device%s\n",
	    (unsigned long long)reg.addr, sc->ro ? ", read-only" : "");
	if (feat_lo & (1U << F_BLK_DISCARD))
		sc->discard = rd(sc, VIRTIO_CONFIG + CFG_MAX_DISCARD);
	strlcpy(sc->dk.dk_name, "vd", sizeof(sc->dk.dk_name));
	sc->dk.dk_secsize = 512;
	sc->dk.dk_nsecs = cap;
	sc->dk.dk_strategy = vioblk_strategy;
	sc->dk.dk_discard = vioblk_discard;
	sc->dk.dk_softc = sc;
	disk_attach(&sc->dk);
	return 0;
}

static const char *const vioblk_compat[] = { "virtio,mmio", NULL };
static const struct cfdriver vioblk_cd = {
	"vio", vioblk_compat, sizeof(struct device), vioblk_attach, 0, 6,
	CD_DEFER | CD_QUIET
};
DRIVER(vioblk_cd);
