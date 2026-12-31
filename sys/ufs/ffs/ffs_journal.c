/*
 * The metadata journal (journal.h has the disk format, docs/journal.md the
 * whole story).
 *
 * Metadata buffers are given back with bdwrite_journal(), which keeps them
 * in the cache, unwritten.  A commit runs under the exclusive mount lock, so
 * between operations, where the metadata in memory is consistent:
 *
 *   1. inodes into their buffers, freed blocks into the maps;
 *   2. everything else dirty goes to the disk: file data, so that no inode
 *      on the disk ever points at blocks that were not written, and what the
 *      transaction before this one still had in the cache;
 *   3. the superblock and all pinned buffers go into the other half of the
 *      journal, one checksum over the lot, and the disk's cache is flushed;
 *   4. the buffers become ordinary delayed writes.
 *
 * Blocks freed by an operation are kept here until the commit: handed out
 * again earlier, a power cut could leave the old directory or indirect block
 * pointing at somebody else's data.  That also means a block the journal has
 * can't be anything else by the time it is replayed.
 */
#include <sys/systm.h>
#include <sys/malloc.h>
#include <sys/proc.h>
#include <sys/buf.h>
#include <sys/conf.h>
#include <sys/vnode.h>
#include <ufs/ffs/ffs_var.h>
#include <ufs/ffs/journal.h>

#define CHUNK		MAXBSIZE	/* the journal is moved in these */
#define RUN		4		/* chunks in one disk command */
#define DUE_BYTES	(4U << 20)	/* this much pinned: commit */
#define DUE_FREES	8192

void	arc4random_buf(void *, size_t);

struct freed {
	daddr_t		 bno;
	long		 size;
};

struct ffsjournal {
	daddr_t		 start;		/* the control block, DEV_BSIZE units */
	uint64_t	 size, half;	/* bytes */
	uint64_t	 nonce, seq;
	uint64_t	 sbsum;		/* superblock of the last transaction */
	struct freed	*freed;		/* waiting for the commit */
	u_int		 nfreed, maxfreed;
	uint64_t	 pending;	/* fragments in freed[] */
	int		 applying;	/* freed[] is going into the maps */
};

/* bytes of the partition behind the file system, where a journal may be */
static int
journal_at(dev_t dev, const struct fs *fs, daddr_t *start, uint64_t *room)
{
	const struct bdevsw *bs = bdevsw_lookup(dev);
	int64_t end, size;

	if (bs == NULL || bs->d_size == NULL)
		return 0;
	end = fsbtodb(fs, fs->fs_size);
	size = bs->d_size(dev);
	if (size < end + (int64_t)(FFSJ_MINSIZE / DEV_BSIZE))
		return 0;
	*start = end;
	*room = (uint64_t)(size - end) * DEV_BSIZE;
	return 1;
}

static uint64_t
ctl_sum(const struct ffsj_ctl *c)
{
	return ffsj_sum(FFSJ_SUMINIT, c, offsetof(struct ffsj_ctl, sum));
}

/* The control block of this file system's journal, if there is one. */
static int
ctl_read(dev_t dev, const struct fs *fs, struct ffsj_ctl *c, daddr_t *start,
    uint64_t *room)
{
	struct buf *bp;
	int err;

	if (!journal_at(dev, fs, start, room))
		return 0;
	if ((err = bread(dev, *start, FFSJ_CTLSIZE, &bp)) == 0)
		memcpy(c, bp->b_data, sizeof(*c));
	BUF_SET(bp, B_INVAL);
	brelse(bp);
	return err == 0 && c->magic == FFSJ_MAGIC &&
	    c->version == FFSJ_VERSION && c->sum == ctl_sum(c) &&
	    c->fsid[0] == fs->fs_id[0] && c->fsid[1] == fs->fs_id[1] &&
	    c->size >= FFSJ_MINSIZE && c->size <= MIN(*room,
	    (uint64_t)FFSJ_MAXSIZE);
}

/* the control block, on stable storage */
static int
ctl_write(struct ffsmount *ump, int state, uint64_t before, uint64_t after)
{
	struct ffsjournal *j = ump->um_j;
	struct buf *bp = getblk(ump->um_dev, j->start, FFSJ_CTLSIZE);
	struct ffsj_ctl *c = bp->b_data;
	int err;

	memset(c, 0, FFSJ_CTLSIZE);
	c->magic = FFSJ_MAGIC;
	c->version = FFSJ_VERSION;
	c->state = state;
	c->fsid[0] = ump->um_fs->fs_id[0];
	c->fsid[1] = ump->um_fs->fs_id[1];
	c->size = j->size;
	c->nonce = j->nonce;
	c->sb_before = before;
	c->sb_after = after;
	c->sum = ctl_sum(c);
	if ((err = bwrite_through(&bp, 1)) == 0)
		err = bflush(ump->um_dev);
	return err;
}

static daddr_t
half_start(daddr_t start, uint64_t half, uint64_t seq)
{
	return start + (FFSJ_CTLSIZE + (seq & 1) * half) / DEV_BSIZE;
}

/* ---- writing a transaction: a stream of bytes, cut into chunks ---- */

struct jstream {
	dev_t		 dev;
	daddr_t		 blkno;		/* of the next chunk */
	struct buf	*run[RUN];
	int		 n, err;
	size_t		 fill;		/* bytes in run[n - 1] */
};

static void
jflush_run(struct jstream *s)
{
	int e;

	if (s->n > 0 && (e = bwrite_through(s->run, s->n)) != 0)
		s->err = e;
	s->n = 0;
	s->fill = 0;
}

static void
jput(struct jstream *s, const void *p, size_t len)
{
	while (len > 0) {
		if (s->n == 0 || s->fill == CHUNK) {
			if (s->n == RUN)
				jflush_run(s);
			s->run[s->n++] = getblk(s->dev, s->blkno, CHUNK);
			s->blkno += CHUNK / DEV_BSIZE;
			s->fill = 0;
		}
		size_t n = MIN(len, CHUNK - s->fill);

		memcpy((char *)s->run[s->n - 1]->b_data + s->fill, p, n);
		s->fill += n;
		p = (const char *)p + n;
		len -= n;
	}
}

static void
jend(struct jstream *s)
{
	if (s->n > 0)
		memset((char *)s->run[s->n - 1]->b_data + s->fill, 0,
		    CHUNK - s->fill);
	jflush_run(s);
}

/* Inodes removed but still open: a replay has to free them. */
static uint32_t
orphans(struct ffsmount *ump, uint64_t *ino)
{
	struct mutex *m = &ump->um_mount->mnt_vmtx;
	struct inode *ip;
	uint32_t n = 0;

	mtx_enter(m);
	TAILQ_FOREACH(ip, &ump->um_inodes, i_list)
		if (DIP(ip)->di_nlink <= 0 && DIP(ip)->di_mode != 0 &&
		    n < FFSJ_MAXORPHAN)
			ino[n++] = ip->i_number;
	mtx_leave(m);
	return n;
}

/*
 * The journal can't take what is pinned (or can't be written): write it all
 * home instead (n of it is in vec), with the journal marked as useless meanwhile.  A power cut
 * now means fsck, as without a journal.
 */
static void
commit_plain(struct ffsmount *ump, struct buf **vec, int n)
{
	struct ffsjournal *j = ump->um_j;

	ctl_write(ump, FFSJ_CLEAN, 0, 0);
	do {
		for (int i = 0; i < n; i++)
			bj_done(vec[i]);
	} while ((n = bj_collect(ump->um_dev, vec, FFSJ_MAXBLK)) > 0);
	bflush(ump->um_dev);
	arc4random_buf(&j->nonce, sizeof(j->nonce));
	ctl_write(ump, FFSJ_ACTIVE, j->sbsum, j->sbsum);
}

/* The exclusive mount lock is held, between operations. */
void
ffs_commit(struct ffsmount *ump)
{
	struct ffsjournal *j = ump->um_j;
	struct fs *fs = ump->um_fs;
	struct buf **vec;
	struct ffsj_tx *tx;
	uint64_t *orph, sbsum, dlen = 0, sum;
	struct ffsj_ent *ent;
	size_t hmax, hlen;
	int n, err;

	ffs_flush_inodes(ump);
	j->applying = 1;
	for (u_int i = 0; i < j->nfreed; i++)
		ffs_blkfree(ump, j->freed[i].bno, j->freed[i].size);
	j->applying = 0;
	j->nfreed = 0;
	j->pending = 0;
	/* data, and the last transaction's blocks: before the superblock is
	 * pinned again, so that the disk has the one that went with them */
	err = bflush(ump->um_dev);
	if (!fs->fs_fmod && bj_bytes(ump->um_dev) == 0)
		return;
	fs->fs_time = nsecrealtime() / 1000000000LL;
	sbsum = ffs_sbupdate(ump, 1);

	hmax = roundup(sizeof(*tx) + FFSJ_MAXBLK * sizeof(*ent) +
	    FFSJ_MAXORPHAN * sizeof(*orph), 4096);
	vec = malloc(FFSJ_MAXBLK * sizeof(*vec), M_TEMP, M_WAITOK);
	tx = malloc(hmax, M_TEMP, M_WAITOK | M_ZERO);
	orph = malloc(FFSJ_MAXORPHAN * sizeof(*orph), M_TEMP, M_WAITOK);
	n = bj_collect(ump->um_dev, vec, FFSJ_MAXBLK);

	tx->magic = FFSJ_TXMAGIC;
	tx->nonce = j->nonce;
	tx->seq = j->seq;
	tx->nblk = n;
	tx->norphan = orphans(ump, orph);
	ent = (struct ffsj_ent *)(tx + 1);
	for (int i = 0; i < n; i++) {
		ent[i].blkno = vec[i]->b_blkno;
		ent[i].len = vec[i]->b_bcount;
		dlen += vec[i]->b_bcount;
	}
	memcpy(&ent[n], orph, tx->norphan * sizeof(*orph));
	hlen = roundup((char *)&ent[n] - (char *)tx +
	    tx->norphan * sizeof(*orph), 4096);
	tx->hlen = hlen;
	tx->dlen = dlen;
	tx->sb_prev = j->sbsum;
	tx->sb_new = sbsum;
	j->sbsum = sbsum;

	if (err != 0 || bj_bytes(ump->um_dev) != 0 || hlen + dlen > j->half) {
		printf("ffs: %s: %s, writing without the journal\n",
		    ump->um_mount->mnt_on, err ? "write error" :
		    "too much for one transaction");
		commit_plain(ump, vec, n);
		goto out;
	}
	sum = ffsj_sum(FFSJ_SUMINIT, tx, hlen);
	for (int i = 0; i < n; i++)
		sum = ffsj_sum(sum, vec[i]->b_data, vec[i]->b_bcount);
	tx->sum = sum;

	struct jstream s = { .dev = ump->um_dev,
	    .blkno = half_start(j->start, j->half, j->seq) };

	jput(&s, tx, hlen);
	for (int i = 0; i < n; i++)
		jput(&s, vec[i]->b_data, vec[i]->b_bcount);
	jend(&s);
	if ((err = bflush(ump->um_dev)) != 0 || s.err != 0) {
		printf("ffs: %s: journal write failed, writing without it\n",
		    ump->um_mount->mnt_on);
		commit_plain(ump, vec, n);
		goto out;
	}
	j->seq++;
	for (int i = 0; i < n; i++)
		bj_done(vec[i]);
out:
	free(vec, M_TEMP, FFSJ_MAXBLK * sizeof(*vec));
	free(tx, M_TEMP, hmax);
	free(orph, M_TEMP, FFSJ_MAXORPHAN * sizeof(*orph));
}

/*
 * ffs_blkfree() on a journaled file system, outside of a commit: remember
 * the blocks, the maps learn of it at the next one.  Returns 0 if the caller
 * should free them now.
 */
int
ffs_journal_free(struct ffsmount *ump, daddr_t bno, long size)
{
	struct ffsjournal *j = ump->um_j;

	if (j == NULL || j->applying)
		return 0;
	if (j->nfreed == j->maxfreed) {
		u_int max = j->maxfreed ? 2 * j->maxfreed : 256;
		struct freed *f = malloc(max * sizeof(*f), M_DEVBUF, M_WAITOK);

		if (j->nfreed)
			memcpy(f, j->freed, j->nfreed * sizeof(*f));
		if (j->maxfreed)
			free(j->freed, M_DEVBUF, j->maxfreed * sizeof(*f));
		j->freed = f;
		j->maxfreed = max;
	}
	j->freed[j->nfreed].bno = bno;
	j->freed[j->nfreed++].size = size;
	j->pending += numfrags(ump->um_fs, size);
	return 1;
}

/* fragments that are free but for the commit, for statfs */
uint64_t
ffs_journal_pending(struct ffsmount *ump)
{
	return ump->um_j != NULL ? ump->um_j->pending : 0;
}

/* mnt_jcheck: after an operation, is it time? */
static void
ffs_jcheck(struct mount *mp)
{
	struct ffsmount *ump = mp->mnt_data;
	struct ffsjournal *j = ump->um_j;
	struct fs *fs = ump->um_fs;
	uint64_t nfree = blkstofrags(fs, fs->fs_cstotal.cs_nbfree) +
	    fs->fs_cstotal.cs_nffree;

	/* short of space: what was deleted is wanted back */
	if (j->nfreed >= DUE_FREES || (j->pending > 0 &&
	    (nfree < 2 * j->pending || nfree < (uint64_t)fs->fs_dsize / 16)) ||
	    bj_bytes(ump->um_dev) >= MIN(DUE_BYTES, j->half / 2))
		ffs_commit(ump);
}

/* mnt_jpending: has the syncer's round anything to commit? */
static int
ffs_jpending(struct mount *mp)
{
	struct ffsmount *ump = mp->mnt_data;
	struct inode *ip;
	int due = ump->um_j->nfreed > 0 || bj_bytes(ump->um_dev) > 0;

	mtx_enter(&mp->mnt_vmtx);
	TAILQ_FOREACH(ip, &ump->um_inodes, i_list)
		if (due || (due = (ip->i_flag & IN_MODIFIED) != 0))
			break;
	mtx_leave(&mp->mnt_vmtx);
	return due;
}

static uint64_t
sb_sum(dev_t dev, const struct fs *fs)
{
	struct buf *bp;
	uint64_t sum = 0;

	if (bread(dev, SBLOCK_UFS2 / DEV_BSIZE, SBLOCKSIZE, &bp) == 0)
		sum = ffsj_sum(FFSJ_SUMINIT, bp->b_data, fs->fs_sbsize);
	brelse(bp);
	return sum;
}

/*
 * A read-write mount: if there is a journal, use it.  Marks the file system
 * unclean on disk either way.
 */
void
ffs_journal_start(struct ffsmount *ump)
{
	struct fs *fs = ump->um_fs;
	struct mount *mp = ump->um_mount;
	struct ffsjournal *j;
	struct ffsj_ctl c;
	daddr_t start;
	uint64_t before, after, room, size;

	fs->fs_clean = 0;
	fs->fs_time = nsecrealtime() / 1000000000LL;
	if (ctl_read(ump->um_dev, fs, &c, &start, &room))
		size = c.size;
	else if (journal_at(ump->um_dev, fs, &start, &room)) {
		/* room behind the file system and none there yet: one is
		 * made (newfs -s leaves the room) */
		size = MIN(rounddown(room, CHUNK), (uint64_t)FFSJ_MAXSIZE);
		printf("ffs: %s: new %llu MiB journal\n", mp->mnt_from,
		    (unsigned long long)(size >> 20));
	} else {
		ffs_sbupdate(ump, 0);
		return;
	}
	j = malloc(sizeof(*j), M_DEVBUF, M_WAITOK | M_ZERO);
	j->start = start;
	j->size = size;
	j->half = rounddown((size - FFSJ_CTLSIZE) / 2, CHUNK);
	arc4random_buf(&j->nonce, sizeof(j->nonce));
	ump->um_j = j;
	/*
	 * A replay wants to see that nobody else wrote the file system since:
	 * the journal gets the superblock as it is and as it is about to be,
	 * and only then is that one written.
	 */
	before = sb_sum(ump->um_dev, fs);
	after = ffs_sbsum(ump);
	j->sbsum = after;
	if (ctl_write(ump, FFSJ_ACTIVE, before, after) != 0) {
		printf("ffs: %s: can't write the journal, not using it\n",
		    mp->mnt_from);
		ffs_journal_stop(ump);
		ffs_sbupdate(ump, 0);
		return;
	}
	ffs_sbupdate(ump, 0);
	bflush(ump->um_dev);
	mp->mnt_jcheck = ffs_jcheck;
	mp->mnt_jpending = ffs_jpending;
}

/* The file system is clean on the disk, or about to be left to fsck. */
void
ffs_journal_stop(struct ffsmount *ump)
{
	struct ffsjournal *j = ump->um_j;

	if (j == NULL)
		return;
	ctl_write(ump, FFSJ_CLEAN, 0, 0);
	ump->um_mount->mnt_jcheck = NULL;
	ump->um_mount->mnt_jpending = NULL;
	ump->um_j = NULL;
	if (j->maxfreed)
		free(j->freed, M_DEVBUF, j->maxfreed * sizeof(*j->freed));
	free(j, M_DEVBUF, sizeof(*j));
}

/* ---- replay ---- */

/* len bytes at off of the half at base */
static int
jread(dev_t dev, daddr_t base, uint64_t off, void *p, size_t len)
{
	while (len > 0) {
		size_t in = off % CHUNK, n = MIN(len, CHUNK - in);
		struct buf *bp;
		int err = bread(dev, base + (off - in) / DEV_BSIZE, CHUNK, &bp);

		if (err) {
			brelse(bp);
			return err;
		}
		memcpy(p, (char *)bp->b_data + in, n);
		brelse(bp);
		p = (char *)p + n;
		off += n;
		len -= n;
	}
	return 0;
}

/*
 * The header of the half at base, if a whole transaction of this mount is
 * there: malloc'ed, hlen bytes.
 */
static struct ffsj_tx *
tx_read(dev_t dev, daddr_t base, uint64_t half, uint64_t nonce, char *tmp)
{
	struct ffsj_tx t, *tx;
	uint64_t sum;

	if (jread(dev, base, 0, &t, sizeof(t)) != 0 ||
	    t.magic != FFSJ_TXMAGIC || t.nonce != nonce ||
	    t.nblk > FFSJ_MAXBLK || t.norphan > FFSJ_MAXORPHAN ||
	    t.hlen % 4096 || t.hlen > half || t.dlen > half - t.hlen ||
	    t.hlen < sizeof(t) + t.nblk * sizeof(struct ffsj_ent) +
	    t.norphan * sizeof(uint64_t) || t.dlen % 8)
		return NULL;
	tx = malloc(t.hlen, M_TEMP, M_WAITOK);
	if (jread(dev, base, 0, tx, t.hlen) != 0)
		goto bad;
	sum = tx->sum;
	tx->sum = 0;
	uint64_t have = ffsj_sum(FFSJ_SUMINIT, tx, t.hlen);
	for (uint64_t off = 0; off < t.dlen; off += CHUNK) {
		size_t n = MIN((uint64_t)CHUNK, t.dlen - off);

		if (jread(dev, base, t.hlen + off, tmp, n) != 0)
			goto bad;
		have = ffsj_sum(have, tmp, n);
	}
	if (have == sum)
		return tx;
bad:
	free(tx, M_TEMP, t.hlen);
	return NULL;
}

static int
tx_apply(dev_t dev, daddr_t base, const struct ffsj_tx *tx, daddr_t end)
{
	const struct ffsj_ent *ent = (const struct ffsj_ent *)(tx + 1);
	uint64_t off = tx->hlen;

	for (uint32_t i = 0; i < tx->nblk; i++) {
		struct buf *bp;
		int err;

		if (ent[i].len == 0 || ent[i].len > MAXBSIZE ||
		    ent[i].len % DEV_BSIZE || ent[i].blkno < 0 ||
		    ent[i].blkno + ent[i].len / DEV_BSIZE > end ||
		    off + ent[i].len > tx->hlen + tx->dlen)
			return EINVAL;
		bp = getblk(dev, ent[i].blkno, ent[i].len);
		if ((err = jread(dev, base, off, bp->b_data, ent[i].len))) {
			BUF_SET(bp, B_INVAL);
			brelse(bp);
			return err;
		}
		BUF_SET(bp, B_DONE);
		if ((err = bwrite(bp)) != 0)
			return err;
		off += ent[i].len;
	}
	return bflush(dev);
}

/*
 * Before a read-write mount: if the last one ended without unmounting and
 * left a journal, bring the file system up to its last commit and mark it
 * clean.  *inop gets the inodes to free once it is mounted (malloc'ed,
 * FFSJ_MAXORPHAN of them); returns how many.  On any doubt nothing is
 * touched, and fsck has to do it.
 */
uint32_t
ffs_journal_replay(dev_t dev, const char *from, uint64_t **inop)
{
	struct buf *bp;
	struct fs *fs, *sb;
	struct ffsj_ctl c;
	struct ffsj_tx *tx[2] = { NULL, NULL }, *t;
	daddr_t start, base[2];
	uint64_t half, disk, room;
	uint32_t norphan = 0;
	char *tmp = NULL;
	int best, err;

	*inop = NULL;
	if (bread(dev, SBLOCK_UFS2 / DEV_BSIZE, SBLOCKSIZE, &bp) != 0) {
		brelse(bp);
		return 0;
	}
	fs = bp->b_data;
	if (fs->fs_magic != FS_UFS2_MAGIC || fs->fs_clean ||
	    fs->fs_sbsize > SBLOCKSIZE || fs->fs_sbsize % 8) {
		brelse(bp);
		return 0;
	}
	sb = malloc(SBLOCKSIZE, M_TEMP, M_WAITOK);
	memcpy(sb, fs, fs->fs_sbsize);
	brelse(bp);
	if (!ctl_read(dev, sb, &c, &start, &room) || c.state != FFSJ_ACTIVE)
		goto out;
	disk = sb_sum(dev, sb);
	half = rounddown((c.size - FFSJ_CTLSIZE) / 2, CHUNK);
	tmp = malloc(CHUNK, M_TEMP, M_WAITOK);
	for (int i = 0; i < 2; i++) {
		base[i] = half_start(start, half, i);
		tx[i] = tx_read(dev, base[i], half, c.nonce, tmp);
	}
	best = tx[1] != NULL && (tx[0] == NULL || tx[1]->seq > tx[0]->seq);
	t = tx[best];
	if (disk != (t ? t->sb_prev : c.sb_before) &&
	    disk != (t ? t->sb_new : c.sb_after)) {
		printf("ffs: %s: written since the journal was, not using it\n",
		    from);
		goto out;
	}
	if (t != NULL) {
		if ((err = tx_apply(dev, base[best], t,
		    fsbtodb(sb, sb->fs_size))) != 0) {
			printf("ffs: %s: journal replay failed (%d)\n", from,
			    err);
			goto out;
		}
		if ((norphan = t->norphan) > 0) {
			*inop = malloc(FFSJ_MAXORPHAN * sizeof(**inop), M_TEMP,
			    M_WAITOK);
			memcpy(*inop, (char *)(t + 1) +
			    t->nblk * sizeof(struct ffsj_ent),
			    norphan * sizeof(**inop));
		}
		printf("ffs: %s: journal replayed, %u blocks\n", from, t->nblk);
	} else
		printf("ffs: %s: journal has nothing to replay\n", from);
	if (bread(dev, SBLOCK_UFS2 / DEV_BSIZE, SBLOCKSIZE, &bp) != 0) {
		brelse(bp);
		goto out;
	}
	((struct fs *)bp->b_data)->fs_clean = 1;
	bwrite(bp);
	bflush(dev);
out:
	for (int i = 0; i < 2; i++)
		if (tx[i] != NULL)
			free(tx[i], M_TEMP, tx[i]->hlen);
	if (tmp != NULL)
		free(tmp, M_TEMP, CHUNK);
	free(sb, M_TEMP, SBLOCKSIZE);
	binval(dev);		/* the sizes may not be what a mount asks for */
	return norphan;
}
