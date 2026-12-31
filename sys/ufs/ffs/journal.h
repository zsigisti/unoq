/*
 * unoq's metadata journal for FFS2, on disk (docs/journal.md).
 *
 * It sits in what the partition has left behind the file system, so fsck_ffs
 * and a kernel without it see a plain FFS2.  A control block, then two halves
 * that take turns: a transaction is all the metadata changed since the one
 * before it, and only the newest complete one is ever replayed.
 */
#ifndef _UFS_FFS_JOURNAL_H_
#define _UFS_FFS_JOURNAL_H_

#define FFSJ_MAGIC	0x6c6e726a716f6e75ULL	/* "unoqjrnl" */
#define FFSJ_TXMAGIC	0x6e7874716f6e75ffULL
#define FFSJ_VERSION	1

#define FFSJ_CTLSIZE	4096			/* the control block */
#define FFSJ_MINSIZE	(8U << 20)
#define FFSJ_MAXSIZE	(64U << 20)
#define FFSJ_MAXBLK	3000			/* blocks in a transaction */
#define FFSJ_MAXORPHAN	2048

#define FFSJ_CLEAN	0			/* nothing to replay */
#define FFSJ_ACTIVE	1			/* mounted read-write */

struct ffsj_ctl {
	uint64_t	magic;
	uint32_t	version;
	uint32_t	state;
	int32_t		fsid[2];	/* of the file system it belongs to */
	uint64_t	size;		/* bytes, this block and both halves */
	uint64_t	nonce;		/* of this mount: older records are void */
	uint64_t	sb_before;	/* superblock at the mount, before */
	uint64_t	sb_after;	/* ... and after it was marked unclean */
	uint64_t	sum;		/* of all the above */
};

struct ffsj_ent {
	int64_t		blkno;		/* DEV_BSIZE units, in the partition */
	uint32_t	len;
	uint32_t	pad;
};

/*
 * At the start of a half: this, the entries, the orphans (inodes removed
 * but still open), padded to 4 KiB; then the blocks, one after another.
 */
struct ffsj_tx {
	uint64_t	magic;
	uint64_t	nonce;
	uint64_t	seq;
	uint32_t	nblk;
	uint32_t	norphan;
	uint64_t	hlen;		/* header, rounded */
	uint64_t	dlen;		/* blocks */
	uint64_t	sb_prev;	/* superblock of the transaction before */
	uint64_t	sb_new;		/* ... and of this one */
	uint64_t	sum;		/* header (this zero) and blocks */
};

/* len is a multiple of 8 */
static inline uint64_t
ffsj_sum(uint64_t h, const void *p, size_t len)
{
	const uint64_t *w = p;

	for (size_t i = 0; i < len / 8; i++) {
		h = (h ^ w[i]) * 0x100000001b3ULL;
		h ^= h >> 29;
	}
	return h;
}
#define FFSJ_SUMINIT	0xcbf29ce484222325ULL

#endif
