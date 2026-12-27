/*
 * Disks: labels, partitions and the block/raw device entry points.
 *
 * Minor numbers follow OpenBSD: unit * MAXPARTITIONSUNIT + partition.
 * A native OpenBSD disklabel is used when present (inside an OpenBSD
 * GPT/MBR partition, or at sector 1 of an unpartitioned disk).
 * Otherwise one is synthesised from the GPT, as OpenBSD does, so tools
 * see every partition; 'c' is always the whole disk.
 */
#include <sys/systm.h>
#include <sys/malloc.h>
#include <sys/proc.h>
#include <sys/buf.h>
#include <sys/conf.h>
#include <sys/disk.h>
#include <sys/disklabel.h>
#include <sys/mutex.h>
#include <sys/rwlock.h>
#include <sys/dkio.h>
#include <sys/uio.h>
#include <sys/vnode.h>
#include <sys/stat.h>
#include <sys/fcntl.h>
#include <machine/cpu.h>
#include <machine/cpufunc.h>

static struct disk *disks[MAXDISKS];
static int ndisks;
const struct bdevsw *bdevsw[NBDEV];

void
bdev_register(int maj, const struct bdevsw *sw)
{
	if (maj >= 0 && maj < NBDEV)
		bdevsw[maj] = sw;
}

const struct bdevsw *
bdevsw_lookup(dev_t dev)
{
	unsigned m = major(dev);
	return m < NBDEV ? bdevsw[m] : NULL;
}

struct disk *
disk_lookup(dev_t dev, int *part)
{
	unsigned u = DISKUNIT(dev);

	if (part)
		*part = DISKPART(dev);
	return u < (unsigned)__atomic_load_n(&ndisks, __ATOMIC_ACQUIRE) ?
	    disks[u] : NULL;
}

/*
 * One request per disk: the driver may sleep while the device works,
 * and requests come from any CPU (boot-time label reads, the buffer
 * cache, the pagedaemon), so dk_busy, guarded by its own mutex, keeps a
 * second request away from the controller.
 */
static struct mutex disk_busy_mtx = MUTEX_INITIALIZER(IPL_BIO);

#define QWANT	16	/* reads in a row that waited: overlap them */
#define WALONE	4	/* writes after a flush that don't overlap */

/* Have the device alone. */
static void
disk_busy_enter(struct disk *dk)
{
	int qoff;

	mtx_enter(&disk_busy_mtx);
	dk->dk_xwait++;
	while (dk->dk_busy || dk->dk_nq > 0) {
		dk->dk_bwanted = 1;
		msleep(&dk->dk_busy, &disk_busy_mtx, 0, "dkbusy", 0);
	}
	dk->dk_xwait--;
	dk->dk_busy = 1;
	dk->dk_busyread = 0;
	dk->dk_qwant = 0;
	qoff = dk->dk_qon;
	dk->dk_qon = 0;
	mtx_leave(&disk_busy_mtx);
	if (qoff)
		dk->dk_qmode(dk, 0);
}

static void	disk_busy_exit(struct disk *);

/*
 * To read or write: alone (0), or together with others (1) while that is on.
 * It is switched on when reads keep having to wait for other reads.
 *
 * The first writes after a flush go alone: that is an fsync(), somebody
 * waits for it, and the next flush needs the device alone anyway.  When more
 * follow, it is a longer write-back, which shall not stop all the reads.
 */
static int
disk_enter(struct disk *dk, int rd)
{
	int counted = 0, want;

	if (dk->dk_qio == NULL || (!rd && __atomic_fetch_add(&dk->dk_nwrite,
	    1, __ATOMIC_RELAXED) < WALONE)) {
		disk_busy_enter(dk);
		return 0;
	}
	mtx_enter(&disk_busy_mtx);
	for (;;) {
		if (!dk->dk_busy && dk->dk_xwait == 0) {
			if (dk->dk_qon) {
				dk->dk_nq++;
				mtx_leave(&disk_busy_mtx);
				return 1;
			}
			break;
		}
		if (rd && dk->dk_busy && dk->dk_busyread && !counted) {
			counted = 1;
			dk->dk_qwant++;
		}
		dk->dk_bwanted = 1;
		msleep(&dk->dk_busy, &disk_busy_mtx, 0, "dkio", 0);
	}
	dk->dk_busy = 1;
	dk->dk_busyread = rd;
	want = rd && dk->dk_qwant >= QWANT;
	mtx_leave(&disk_busy_mtx);
	if (!want)
		return 0;
	if (dk->dk_qmode(dk, 1) != 0) {
		dk->dk_qio = NULL;		/* never mind, then */
		return 0;
	}
	mtx_enter(&disk_busy_mtx);
	dk->dk_qon = 1;
	dk->dk_nq++;
	mtx_leave(&disk_busy_mtx);
	disk_busy_exit(dk);
	return 1;
}

static void
disk_exit(struct disk *dk, int shared)
{
	if (!shared) {
		disk_busy_exit(dk);
		return;
	}
	mtx_enter(&disk_busy_mtx);
	if (--dk->dk_nq == 0 && dk->dk_bwanted) {
		dk->dk_bwanted = 0;
		wakeup(&dk->dk_busy);
	}
	mtx_leave(&disk_busy_mtx);
}

static void
disk_busy_exit(struct disk *dk)
{
	mtx_enter(&disk_busy_mtx);
	dk->dk_busy = 0;
	if (dk->dk_bwanted) {
		dk->dk_bwanted = 0;
		wakeup(&dk->dk_busy);
	}
	mtx_leave(&disk_busy_mtx);
}

int
disk_count(void)
{
	return __atomic_load_n(&ndisks, __ATOMIC_ACQUIRE);
}

/* "sd0:0123456789abcdef,sd1:": the names and their labels' DUIDs */
int
disk_names(char *buf, size_t len)
{
	size_t o = 0;

	buf[0] = 0;
	for (int i = 0; i < disk_count() && o + 40 < len; i++) {
		struct disk *dk = disks[i];
		u_char uid[8];
		int set = 0;

		mtx_enter(&dk->dk_mtx);
		memcpy(uid, dk->dk_label.d_uid, sizeof(uid));
		mtx_leave(&dk->dk_mtx);
		o += snprintf(buf + o, len - o, "%s%s%d:", i ? "," : "",
		    dk->dk_name, dk->dk_unit);
		for (int j = 0; j < 8; j++)
			set |= uid[j];
		for (int j = 0; set && j < 8; j++)
			o += snprintf(buf + o, len - o, "%02x", uid[j]);
	}
	return (int)o;
}

int
disk_stats(struct diskstats *ds, int max)
{
	uint64_t hz_ = READ_SPECIALREG(cntfrq_el0);
	int n = MIN(disk_count(), max);

	memset(ds, 0, n * sizeof(*ds));
	for (int i = 0; i < n; i++, ds++) {
		struct disk *dk = disks[i];
		uint64_t t = dk->dk_time;

		snprintf(ds->ds_name, sizeof(ds->ds_name), "%s%d",
		    dk->dk_name, dk->dk_unit);
		ds->ds_busy = dk->dk_busy || dk->dk_nq > 0;
		ds->ds_rxfer = dk->dk_xfers[0];
		ds->ds_wxfer = dk->dk_xfers[1];
		ds->ds_seek = ds->ds_rxfer + ds->ds_wxfer;
		ds->ds_rbytes = dk->dk_bytes[0];
		ds->ds_wbytes = dk->dk_bytes[1];
		ds->ds_time.tv_sec = t / hz_;
		ds->ds_time.tv_usec = t % hz_ * 1000000 / hz_;
	}
	return n;
}

static void	disk_run(struct disk *, struct buf **, int);

/* Requests to the driver: n adjacent buffers, all reads or all writes. */
static void
disk_dostrategyv(struct disk *dk, struct buf **bufs, int n)
{
	int wr = (bufs[0]->b_flags & B_READ) == 0;
	uint64_t bytes = 0, t0;

	for (int i = 0; i < n; i++)
		bytes += bufs[i]->b_bcount;
	t0 = READ_SPECIALREG(cntvct_el0);
	disk_run(dk, bufs, n);
	/* overlapping requests each count their time: close enough */
	__atomic_add_fetch(&dk->dk_time, READ_SPECIALREG(cntvct_el0) - t0,
	    __ATOMIC_RELAXED);
	__atomic_add_fetch(&dk->dk_xfers[wr], 1, __ATOMIC_RELAXED);
	__atomic_add_fetch(&dk->dk_bytes[wr], bytes, __ATOMIC_RELAXED);
}

static void
disk_run(struct disk *dk, struct buf **bufs, int n)
{
	if (disk_enter(dk, (bufs[0]->b_flags & B_READ) != 0)) {
		int err = dk->dk_qio(dk, bufs, n);

		disk_exit(dk, 1);
		if (err == 0)
			return;
		/* not that way: alone, which ends the queue */
		disk_busy_enter(dk);
	}
	if (dk->dk_strategyv != NULL)
		dk->dk_strategyv(dk, bufs, n);
	else
		for (int i = 0; i < n; i++)
			dk->dk_strategy(dk, bufs[i]);
	disk_exit(dk, 0);
}

static void
disk_dostrategy(struct disk *dk, struct buf *bp)
{
	disk_dostrategyv(dk, &bp, 1);
}

/* May a driver sleep here?  (A process context, not an interrupt.) */
int
disk_io_can_sleep(void)
{
	return !in_interrupt() && curproc != NULL &&
	    curproc != curcpu()->ci_idleproc;
}

/* ---- sector I/O used by the label code (bypasses the cache) ---- */

static int
disk_rw_sec(struct disk *dk, uint64_t sec, void *data, size_t len, int rd)
{
	struct buf *bp = geteblk(len);
	int err;

	if (!rd)
		memcpy(bp->b_data, data, len);
	bp->b_flags = B_BUSY | B_RAW | (rd ? B_READ : B_WRITE);
	bp->b_dev = NODEV;
	bp->b_rawblkno = sec;
	bp->b_bcount = bp->b_resid = len;
	bp->b_error = 0;
	disk_dostrategy(dk, bp);
	err = biowait(bp);
	if (rd && err == 0)
		memcpy(data, bp->b_data, len);
	BUF_SET(bp, B_INVAL);
	brelse(bp);
	return err;
}

static uint16_t
disk_cksum(struct disklabel *lp)
{
	uint16_t *p = (uint16_t *)lp, sum = 0;
	uint16_t *end = (uint16_t *)&lp->d_partitions[lp->d_npartitions];

	while (p < end)
		sum ^= *p++;
	return sum;
}

static void
label_defaults(struct disk *dk, struct disklabel *lp)
{
	memset(lp, 0, sizeof(*lp));
	lp->d_magic = lp->d_magic2 = DISKMAGIC;
	lp->d_version = 1;
	lp->d_secsize = dk->dk_secsize;
	lp->d_nsectors = 63;
	lp->d_ntracks = 255;
	lp->d_secpercyl = 63 * 255;
	lp->d_ncylinders = dk->dk_nsecs / lp->d_secpercyl;
	DL_SETDSIZE(lp, dk->dk_nsecs);
	DL_SETBSTART(lp, 0);
	DL_SETBEND(lp, dk->dk_nsecs);
	strlcpy(lp->d_typename, dk->dk_name, sizeof(lp->d_typename));
	strlcpy(lp->d_packname, "fictitious", sizeof(lp->d_packname));
	lp->d_npartitions = MAXPARTITIONS;
	DL_SETPSIZE(&lp->d_partitions[RAW_PART], dk->dk_nsecs);
	lp->d_partitions[RAW_PART].p_fstype = FS_UNUSED;
}

/* bytes of a label on disk: the header plus MAXPARTITIONS entries */
#define LABEL_ONDISK	offsetof(struct disklabel, d_partitions[MAXPARTITIONS])
_Static_assert(LABEL_ONDISK + LABELOFFSET <= 512, "label fits a sector");

static const uint8_t uuid_openbsd[16] = { 0xa0, 0xc7, 0x4c, 0x82, 0xa8, 0x36,
    0xe3, 0x11, 0x89, 0x0a, 0x95, 0x25, 0x19, 0xad, 0x3f, 0x61 };
static const uint8_t uuid_efi[16] = { 0x28, 0x73, 0x2a, 0xc1, 0x1f, 0xf8,
    0xd2, 0x11, 0xba, 0x4b, 0x00, 0xa0, 0xc9, 0x3e, 0xc9, 0x3b };
static const uint8_t uuid_linux[16] = { 0xaf, 0x3d, 0xc6, 0x0f, 0x83, 0x84,
    0x72, 0x47, 0x8e, 0x79, 0x3d, 0x69, 0xd8, 0x47, 0x7d, 0xe4 };

static int
try_native(struct disk *dk, uint64_t sec, struct disklabel *out)
{
	char *b = malloc(dk->dk_secsize, M_TEMP, M_WAITOK);
	struct disklabel *lp = (struct disklabel *)(b + LABELOFFSET);
	int ok = 0;

	if (disk_rw_sec(dk, sec, b, dk->dk_secsize, 1) == 0 &&
	    lp->d_magic == DISKMAGIC && lp->d_magic2 == DISKMAGIC &&
	    lp->d_npartitions <= MAXPARTITIONS && disk_cksum(lp) == 0) {
		memset(out, 0, sizeof(*out));
		memcpy(out, lp, LABEL_ONDISK);
		ok = 1;
	}
	free(b, M_TEMP, dk->dk_secsize);
	return ok;
}

static void
disk_readlabel(struct disk *dk)
{
	struct disklabel *lp = malloc(sizeof(*lp), M_TEMP, M_WAITOK);
	uint8_t *s0 = malloc(512, M_TEMP, M_WAITOK);
	uint8_t *s1 = malloc(512, M_TEMP, M_WAITOK);
	int letter = 0, gpt = 0, native = 0, canwrite = 0;
	uint64_t labelsec = 0;

	rw_assert_wrlock(&dk->dk_lblock);
	label_defaults(dk, lp);
	if (disk_rw_sec(dk, 0, s0, 512, 1) || disk_rw_sec(dk, 1, s1, 512, 1))
		goto out;

	struct gpt_header *gh = (struct gpt_header *)s1;
	if (gh->gh_sig == GPTSIGNATURE) {
		uint32_t n = MIN(gh->gh_part_num, 128), esz = gh->gh_part_size;
		uint64_t lba = gh->gh_part_lba;
		size_t bytes = roundup(n * esz, 512);
		uint8_t *ents = malloc(bytes, M_TEMP, M_WAITOK);
		gpt = 1;
		if (esz >= sizeof(struct gpt_partition) &&
		    disk_rw_sec(dk, lba, ents, bytes, 1) == 0) {
			for (uint32_t i = 0; i < n; i++) {
				struct gpt_partition *gp =
				    (struct gpt_partition *)(ents + i * esz);
				uint64_t st = gp->gp_lba_start;
				uint64_t en = gp->gp_lba_end;
				static const uint8_t zero[16];
				if (memcmp(&gp->gp_type, zero, 16) == 0 || en < st)
					continue;
				if (memcmp(&gp->gp_type, uuid_openbsd, 16) == 0) {
					labelsec = st + LABELSECTOR;
					canwrite = 1;
					if (try_native(dk, labelsec, lp)) {
						native = 1;
						free(ents, M_TEMP, bytes);
						goto out;
					}
				}
				/* spoof: next free letter, skipping 'c' */
				if (letter == RAW_PART)
					letter++;
				if (letter >= MAXPARTITIONS)
					continue;
				struct partition *pp =
				    &lp->d_partitions[letter++];
				DL_SETPOFFSET(pp, st);
				DL_SETPSIZE(pp, en - st + 1);
				pp->p_fstype =
				    memcmp(&gp->gp_type, uuid_efi, 16) == 0 ?
				    FS_MSDOS :
				    memcmp(&gp->gp_type, uuid_linux, 16) == 0 ?
				    FS_EXT2FS :
				    memcmp(&gp->gp_type, uuid_openbsd, 16) == 0 ?
				    FS_BSDFFS : FS_OTHER;
			}
		}
		free(ents, M_TEMP, bytes);
	}
	if (!gpt && s0[510] == 0x55 && s0[511] == 0xaa) {
		/* MBR: an OpenBSD (0xA6) partition holds the label */
		for (int i = 0; i < 4; i++) {
			uint8_t *e = s0 + DOSPARTOFF + 16 * i;
			uint32_t st = e[8] | e[9] << 8 | e[10] << 16 |
			    (uint32_t)e[11] << 24;
			uint32_t sz = e[12] | e[13] << 8 | e[14] << 16 |
			    (uint32_t)e[15] << 24;
			if (e[4] == DOSPTYP_OPENBSD) {
				labelsec = st + LABELSECTOR;
				canwrite = 1;
				if (try_native(dk, labelsec, lp)) {
					native = 1;
					goto out;
				}
			} else if (e[4] != 0 && letter < MAXPARTITIONS) {
				if (letter == RAW_PART)
					letter++;
				struct partition *pp =
				    &lp->d_partitions[letter++];
				DL_SETPOFFSET(pp, st);
				DL_SETPSIZE(pp, sz);
				pp->p_fstype = FS_OTHER;
			}
		}
	} else if (!gpt) {
		/* unpartitioned disk: label at sector 1, as on OpenBSD */
		labelsec = LABELSECTOR;
		canwrite = 1;
		if (try_native(dk, LABELSECTOR, lp))
			native = 1;
	}
out:
	free(s0, M_TEMP, 512);
	free(s1, M_TEMP, 512);
	DL_SETPSIZE(&lp->d_partitions[RAW_PART], dk->dk_nsecs);
	DL_SETPOFFSET(&lp->d_partitions[RAW_PART], 0);
	mtx_enter(&dk->dk_mtx);
	dk->dk_label = *lp;
	dk->dk_native = native;
	dk->dk_canwrite = canwrite;
	dk->dk_labelsec = labelsec;
	mtx_leave(&dk->dk_mtx);
	free(lp, M_TEMP, sizeof(*lp));
}

static int
disk_writelabel(struct disk *dk, struct disklabel *nl)
{
	char *b;
	int err;

	rw_assert_wrlock(&dk->dk_lblock);	/* keeps dk_labelsec stable */
	if (!dk->dk_canwrite)
		return EINVAL;	/* needs an OpenBSD partition (or no MBR/GPT) */
	nl->d_magic = nl->d_magic2 = DISKMAGIC;
	nl->d_checksum = 0;
	nl->d_checksum = disk_cksum(nl);
	b = malloc(dk->dk_secsize, M_TEMP, M_WAITOK | M_ZERO);
	if ((err = disk_rw_sec(dk, dk->dk_labelsec, b, dk->dk_secsize, 1)) == 0) {
		if (nl->d_npartitions > MAXPARTITIONS)
			nl->d_npartitions = MAXPARTITIONS;
		nl->d_checksum = 0;
		nl->d_checksum = disk_cksum(nl);
		memcpy(b + LABELOFFSET, nl, LABEL_ONDISK);
		err = disk_rw_sec(dk, dk->dk_labelsec, b, dk->dk_secsize, 0);
	}
	free(b, M_TEMP, dk->dk_secsize);
	if (err == 0) {
		mtx_enter(&dk->dk_mtx);
		dk->dk_label = *nl;
		dk->dk_native = 1;
		mtx_leave(&dk->dk_mtx);
	}
	return err;
}

int
disk_attach(struct disk *dk)
{
	if (ndisks >= MAXDISKS)
		return -1;
	mtx_init(&dk->dk_mtx, IPL_BIO);
	rw_init(&dk->dk_lblock, "disklabel");
	dk->dk_unit = ndisks;	/* one namespace across drivers, keeps minors simple */
	rw_enter_write(&dk->dk_lblock);
	disk_readlabel(dk);
	rw_exit_write(&dk->dk_lblock);
	disks[ndisks] = dk;	/* visible to disk_lookup only once ready */
	__atomic_store_n(&ndisks, ndisks + 1, __ATOMIC_RELEASE);
	printf("%s%d: %llu MiB, %s label", dk->dk_name, dk->dk_unit,
	    dk->dk_nsecs / 2048, dk->dk_native ? "native" : "spoofed");
	for (int i = 0; i < MAXPARTITIONS; i++) {
		struct partition *pp = &dk->dk_label.d_partitions[i];
		if (i != RAW_PART && DL_GETPSIZE(pp))
			printf(" %c", 'a' + i);
	}
	printf("\n");
	return 0;
}

/* "vd0a" -> block device number */
int
disk_byname(const char *name, dev_t *devp)
{
	for (int u = 0; u < ndisks; u++) {
		size_t nl = strlen(disks[u]->dk_name);
		if (strncmp(name, disks[u]->dk_name, nl) != 0)
			continue;
		char *end;
		long unit = strtol(name + nl, &end, 10);
		if (end == name + nl || unit != u || end[0] < 'a' ||
		    end[0] >= 'a' + MAXPARTITIONS || end[1] != 0)
			continue;
		*devp = makedev(BDEV_DISK, DISKMINOR(u, end[0] - 'a'));
		return 0;
	}
	return ENXIO;
}

/* ---- device entry points ---- */

/* Size of a partition in sectors, under the label mutex. */
static uint64_t
disk_psize(struct disk *dk, int part)
{
	uint64_t size;

	mtx_enter(&dk->dk_mtx);
	size = DL_GETPSIZE(&dk->dk_label.d_partitions[part]);
	mtx_leave(&dk->dk_mtx);
	return size;
}

/* Translate a partition-relative request; returns 0 if done (error/EOF). */
static int
disk_bounds(struct disk *dk, int part, struct buf *bp)
{
	uint64_t size = 0, off = 0, nsec = howmany(bp->b_bcount, 512);

	if (part < MAXPARTITIONS) {
		struct partition *pp = &dk->dk_label.d_partitions[part];

		mtx_enter(&dk->dk_mtx);
		size = DL_GETPSIZE(pp);
		off = DL_GETPOFFSET(pp);
		mtx_leave(&dk->dk_mtx);
	}
	if (size == 0) {
		bp->b_error = ENXIO;
		goto bad;
	}
	if (bp->b_blkno < 0 || (uint64_t)bp->b_blkno + nsec > size) {
		if ((uint64_t)bp->b_blkno == size) {
			bp->b_resid = bp->b_bcount;	/* EOF */
			biodone(bp);
			return 0;
		}
		bp->b_error = EINVAL;
		goto bad;
	}
	bp->b_rawblkno = bp->b_blkno + off;
	return 1;
bad:
	BUF_SET(bp, B_ERROR);
	biodone(bp);
	return 0;
}

static void
disk_strategy(struct buf *bp)
{
	int part;
	struct disk *dk = disk_lookup(bp->b_dev, &part);

	if (dk == NULL) {
		bp->b_error = ENXIO;
		BUF_SET(bp, B_ERROR);
		biodone(bp);
		return;
	}
	if (!disk_bounds(dk, part, bp))
		return;
	disk_dostrategy(dk, bp);
}

/* Adjacent buffers of one partition, all reads or all writes. */
static void
disk_strategyv(struct buf **bufs, int n)
{
	int part, k = 0;
	struct disk *dk = disk_lookup(bufs[0]->b_dev, &part);

	if (dk == NULL) {
		for (int i = 0; i < n; i++)
			disk_strategy(bufs[i]);
		return;
	}
	/* a buffer out of bounds is completed (with its error) here; only
	 * the last ones can be, so the rest are still adjacent */
	while (k < n && disk_bounds(dk, part, bufs[k]))
		k++;
	for (int i = k + 1; i < n; i++)
		disk_strategy(bufs[i]);
	if (k == 0)
		return;
	disk_dostrategyv(dk, bufs, k);
}

/* What was written so far survives a power cut once this returns 0. */
static int
disk_flush(dev_t dev)
{
	int part, err = 0, e;

	for (int u = 0; u < MAXDISKS; u++) {
		struct disk *dk = dev == NODEV ? (u < ndisks ? disks[u] :
		    NULL) : disk_lookup(dev, &part);

		if (dk != NULL && dk->dk_flush != NULL) {
			disk_busy_enter(dk);
			__atomic_store_n(&dk->dk_nwrite, 0, __ATOMIC_RELAXED);
			if ((e = dk->dk_flush(dk)) != 0)
				err = e;
			disk_busy_exit(dk);
		}
		if (dev != NODEV)
			break;
	}
	return err;
}

/* A partition's blocks that hold nothing (any more). */
static int
disk_discard(dev_t dev, daddr_t blkno, uint64_t n)
{
	uint64_t size = 0, off = 0;
	int part, err;
	struct disk *dk = disk_lookup(dev, &part);

	if (dk == NULL || part >= MAXPARTITIONS)
		return ENXIO;
	if (dk->dk_discard == NULL)
		return EOPNOTSUPP;
	if (dk->dk_readonly)
		return EROFS;
	mtx_enter(&dk->dk_mtx);
	size = DL_GETPSIZE(&dk->dk_label.d_partitions[part]);
	off = DL_GETPOFFSET(&dk->dk_label.d_partitions[part]);
	mtx_leave(&dk->dk_mtx);
	if (n == 0 || blkno < 0 || (uint64_t)blkno >= size ||
	    n > size - (uint64_t)blkno)
		return EINVAL;
	disk_busy_enter(dk);
	err = dk->dk_discard(dk, off + (uint64_t)blkno, n);
	disk_busy_exit(dk);
	return err;
}

int
disk_isreadonly(dev_t dev)
{
	int part;
	struct disk *dk = disk_lookup(dev, &part);

	return dk != NULL && dk->dk_readonly;
}

static int
disk_open(dev_t dev, int flags, struct proc *p)
{
	int part;
	struct disk *dk = disk_lookup(dev, &part);

	if (dk == NULL || part >= MAXPARTITIONS)
		return ENXIO;
	if ((flags & FWRITE) && dk->dk_readonly)
		return EROFS;
	if (part != RAW_PART && disk_psize(dk, part) == 0)
		return ENXIO;
	return 0;
}

static int
disk_close(dev_t dev, int flags, struct proc *p)
{
	bflush(makedev(BDEV_DISK, minor(dev)));
	return 0;
}

/*
 * Partitions moved: cached blocks were read through the old offsets
 * (a spoofed "a" is some other partition), so forget them.
 */
static void
disk_relabeled(struct disk *dk)
{
	for (int part = 0; part < MAXPARTITIONS; part++)
		binval(makedev(BDEV_DISK, DISKMINOR(dk->dk_unit, part)));
}

static int
disk_ioctl(dev_t dev, u_long cmd, void *data, int fflag, struct proc *p)
{
	int part, err;
	struct disk *dk = disk_lookup(dev, &part);

	if (dk == NULL)
		return ENXIO;
	switch (cmd) {
	case DIOCGDINFO:
	case DIOCGPDINFO:
		mtx_enter(&dk->dk_mtx);
		*(struct disklabel *)data = dk->dk_label;
		mtx_leave(&dk->dk_mtx);
		return 0;
	case DIOCRLDINFO:
		rw_enter_write(&dk->dk_lblock);
		disk_readlabel(dk);
		rw_exit_write(&dk->dk_lblock);
		disk_relabeled(dk);
		return 0;
	case DIOCSDINFO:
	case DIOCWDINFO:
		if (!(fflag & FWRITE))
			return EBADF;
		if ((err = suser(p)) != 0)
			return err;
		rw_enter_write(&dk->dk_lblock);
		if (cmd == DIOCSDINFO) {
			mtx_enter(&dk->dk_mtx);
			dk->dk_label = *(struct disklabel *)data;
			mtx_leave(&dk->dk_mtx);
			err = 0;
		} else
			err = disk_writelabel(dk, (struct disklabel *)data);
		rw_exit_write(&dk->dk_lblock);
		disk_relabeled(dk);
		return err;
	}
	if (dk->dk_ioctl) {	/* wave1-emmc */
		/* as a request: the driver's state is not shared with I/O */
		disk_busy_enter(dk);
		err = dk->dk_ioctl(dk, cmd, data, fflag, p);
		disk_busy_exit(dk);
		return err;
	}
	return ENOTTY;
}

static int64_t
disk_size(dev_t dev)
{
	int part;
	struct disk *dk = disk_lookup(dev, &part);

	if (dk == NULL || part >= MAXPARTITIONS)
		return -1;
	return disk_psize(dk, part);
}

/*
 * The large part of a raw transfer: 64 KiB buffers, up to four to a
 * command.  More memory than that in one piece may be hard to find.
 * Reads have a second command under way while the first is copied out.
 */
#define RAWCHUNK	(64 * 1024)
#define RAWRUN		(MAXRUN / RAWCHUNK)

static void
raw_setup(struct buf **run, int n, dev_t dev, uint64_t blk, int rw)
{
	for (int i = 0; i < n; i++) {
		struct buf *bp = run[i];

		bp->b_flags = B_BUSY | B_RAW | (rw == UIO_READ ? B_READ : 0);
		/* the block device: bstrategy_async() finds the driver by it */
		bp->b_dev = makedev(BDEV_DISK, minor(dev));
		bp->b_blkno = blk + i * btodb(RAWCHUNK);
		bp->b_bcount = bp->b_resid = RAWCHUNK;
		bp->b_error = 0;
	}
}

static int
disk_rawrun(dev_t dev, struct uio *uio, int rw, uint64_t psize)
{
	struct buf *run[2][RAWRUN];
	int nb[2] = { 0, 0 }, n[2] = { 0, 0 }, cur = 0, err = 0, e;
	uint64_t blk = (uint64_t)(uio->uio_offset / DEV_BSIZE);
	size_t left = uio->uio_resid;		/* not yet asked for */

	for (;;) {
		/* reads: ask for the next piece as well; writes: one by one */
		for (int k = 0; k < (rw == UIO_READ ? 2 : 1); k++) {
			int w = (cur + k) % 2, m;

			if (n[w] != 0 || err != 0)
				continue;
			m = MIN(left / RAWCHUNK, RAWRUN);
			/* the end of the partition is for the caller */
			while (m > 0 && blk + m * btodb(RAWCHUNK) > psize)
				m--;
			if (m < 2)
				break;
			for (; nb[w] < m; nb[w]++)
				run[w][nb[w]] = geteblk(RAWCHUNK);
			raw_setup(run[w], m, dev, blk, rw);
			for (int i = 0; i < m && rw == UIO_WRITE; i++)
				if ((err = uiomove(run[w][i]->b_data, RAWCHUNK,
				    uio)) != 0)
					goto out;
			n[w] = m;
			blk += m * btodb(RAWCHUNK);
			left -= m * RAWCHUNK;
			if (rw == UIO_WRITE || !bstrategy_async(run[w], m))
				disk_strategyv(run[w], m);
		}
		if (n[cur] == 0)
			break;
		for (int i = 0; i < n[cur]; i++)	/* all, always */
			if ((e = biowait(run[cur][i])) != 0 && err == 0)
				err = e;
		if (rw == UIO_WRITE)
			binval(makedev(BDEV_DISK, minor(dev)));
		for (int i = 0; i < n[cur] && err == 0 && rw == UIO_READ; i++)
			err = uiomove(run[cur][i]->b_data, RAWCHUNK, uio);
		n[cur] = 0;
		cur = rw == UIO_READ ? !cur : cur;
	}
out:
	for (int w = 0; w < 2; w++)
		while (nb[w] > 0) {
			BUF_SET(run[w][--nb[w]], B_INVAL);
			brelse(run[w][nb[w]]);
		}
	return err;
}

/* Raw access: chunked, uncached transfers straight to the driver. */
static int
disk_rawio(dev_t dev, struct uio *uio, int rw)
{
	size_t chunk = 64 * 1024;
	struct buf *bp;
	struct disk *dk;
	int part, err = 0;
	uint64_t psize;

	if (uio->uio_offset % DEV_BSIZE)
		return EINVAL;
	if ((dk = disk_lookup(dev, &part)) == NULL || part >= MAXPARTITIONS)
		return ENXIO;
	psize = disk_psize(dk, part);
	if ((err = disk_rawrun(dev, uio, rw, psize)) != 0 ||
	    uio->uio_resid == 0)
		return err;
	/* small transfers (swap pages) must not need 64 KiB contiguous */
	if ((size_t)uio->uio_resid < chunk)
		chunk = roundup((size_t)uio->uio_resid, DEV_BSIZE);
	bp = geteblk(chunk);
	while (uio->uio_resid > 0 && err == 0) {
		size_t n = MIN(chunk, (size_t)uio->uio_resid);
		size_t full = n & ~(DEV_BSIZE - 1);
		size_t rem = n - full;

		/*
		 * A write can't end mid-sector: whole sectors go as they
		 * are, and a short tail (only possible on the final piece,
		 * where n == uio_resid) is merged into its sector by a
		 * read-modify-write that keeps the bytes not provided.
		 */
		if (rw == UIO_WRITE) {
			if (full) {
				bp->b_flags = B_BUSY | B_RAW;
				bp->b_dev = dev;
				bp->b_blkno = uio->uio_offset / DEV_BSIZE;
				bp->b_bcount = full;
				bp->b_error = 0;
				if ((err = uiomove(bp->b_data, full, uio)) != 0)
					break;
				disk_strategy(bp);
				if ((err = biowait(bp)) != 0)
					break;
				binval(makedev(BDEV_DISK, minor(dev)));
			}
			if (rem == 0)
				continue;
			off_t boff = uio->uio_offset;
			bp->b_flags = B_BUSY | B_RAW | B_READ;
			bp->b_dev = dev;
			bp->b_blkno = boff / DEV_BSIZE;
			bp->b_bcount = DEV_BSIZE;
			bp->b_error = 0;
			disk_strategy(bp);
			if ((err = biowait(bp)) != 0)
				break;
			if ((err = uiomove(bp->b_data, rem, uio)) != 0)
				break;
			bp->b_flags = B_BUSY | B_RAW;
			bp->b_bcount = DEV_BSIZE;
			disk_strategy(bp);
			if ((err = biowait(bp)) != 0)
				break;
			binval(makedev(BDEV_DISK, minor(dev)));
			break;
		}

		/* reads: clamp the request to the sectors left in the part */
		size_t nb = roundup(n, DEV_BSIZE);
		uint64_t blk = (uint64_t)(uio->uio_offset / DEV_BSIZE);
		if (blk >= psize)
			break;	/* EOF */
		uint64_t maxb = (psize - blk) * DEV_BSIZE;
		if (nb > maxb)
			nb = maxb;
		bp->b_flags = B_BUSY | B_RAW | B_READ;
		bp->b_dev = dev;
		bp->b_blkno = uio->uio_offset / DEV_BSIZE;
		bp->b_bcount = nb;
		bp->b_error = 0;
		disk_strategy(bp);
		if ((err = biowait(bp)) != 0)
			break;
		size_t done = nb - bp->b_resid;
		if (done == 0)
			break;	/* EOF */
		err = uiomove(bp->b_data, MIN(done, (size_t)uio->uio_resid),
		    uio);
	}
	BUF_SET(bp, B_INVAL);
	brelse(bp);
	return err;
}

static int
rdisk_read(dev_t dev, struct uio *uio, int ioflag)
{
	return disk_rawio(dev, uio, UIO_READ);
}

static int
rdisk_write(dev_t dev, struct uio *uio, int ioflag)
{
	return disk_rawio(dev, uio, UIO_WRITE);
}

static const struct bdevsw disk_bdevsw = {
	"disk", disk_open, disk_close, disk_strategy, disk_ioctl, disk_size,
	disk_strategyv, disk_flush, disk_discard
};

static const struct cdevsw rdisk_cdevsw = {
	"rdisk", disk_open, disk_close, rdisk_read, rdisk_write, disk_ioctl,
	NULL, NULL, NULL
};

void
disk_init(void)
{
	bufinit();
	bdev_register(BDEV_DISK, &disk_bdevsw);
	cdev_register(CDEV_RDISK, &rdisk_cdevsw);
}

/* /dev/<name><unit><part> and /dev/r<name><unit><part> for each disk. */
void	make_node(const char *, enum vtype, mode_t, dev_t);

void
disk_mknodes(void)
{
	char path[32];

	for (int u = 0; u < ndisks; u++) {
		struct disk *dk = disks[u];
		for (int i = 0; i < MAXPARTITIONS; i++) {
			/* all of a-p, as MAKEDEV does: labels change */
			dev_t m = DISKMINOR(u, i);
			snprintf(path, sizeof(path), "/dev/%s%d%c",
			    dk->dk_name, u, 'a' + i);
			make_node(path, VBLK, 0640, makedev(BDEV_DISK, m));
			snprintf(path, sizeof(path), "/dev/r%s%d%c",
			    dk->dk_name, u, 'a' + i);
			make_node(path, VCHR, 0640, makedev(CDEV_RDISK, m));
		}
	}
}
