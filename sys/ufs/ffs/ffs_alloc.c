/*
 * FFS2 block, fragment and inode allocation.
 *
 * Every change keeps the per-cylinder-group summaries consistent the
 * way fsck_ffs pass 5 checks them: free-block bitmap, fragment run
 * counts (cg_frsum), cluster map and sums, cs_nbfree/cs_nffree/
 * cs_nifree/cs_ndir in the cg, in fs_cs[] and in fs_cstotal.
 * ffs_clusteracct is OpenBSD's (BSD licence).
 */
#include <sys/systm.h>
#include <sys/malloc.h>
#include <sys/buf.h>
#include <sys/vnode.h>
#include <sys/stat.h>
#include <sys/conf.h>
#include <sys/fstrim.h>
#include <ufs/ffs/ffs_var.h>

#ifndef NBBY
#define NBBY	8
#endif
#define setbit(a, i)	((a)[(i) / NBBY] |= 1 << ((i) % NBBY))
#define clrbit(a, i)	((a)[(i) / NBBY] &= ~(1 << ((i) % NBBY)))
#define isset(a, i)	((a)[(i) / NBBY] & (1 << ((i) % NBBY)))

void	arc4random_buf(void *, size_t);

/* ---- cylinder group buffers ---- */

static int
cg_read(struct ffsmount *ump, int cg, struct buf **bpp, struct cg **cgpp)
{
	struct fs *fs = ump->um_fs;
	int err = bread(ump->um_dev, fsbtodb(fs, cgtod(fs, cg)),
	    fs->fs_cgsize, bpp);

	if (err) {
		brelse(*bpp);
		return err;
	}
	*cgpp = (struct cg *)(*bpp)->b_data;
	if (!cg_chkmagic(*cgpp)) {
		printf("ffs: cylinder group %d: bad magic\n", cg);
		brelse(*bpp);
		return EIO;
	}
	return 0;
}

static void
cg_done(struct ffsmount *ump, struct buf *bp, struct cg *cgp)
{
	cgp->cg_ffs2_time = cgp->cg_time = 
	    nsecrealtime() / 1000000000LL;
	ump->um_fs->fs_fmod = 1;
	/* fsck rebuilds the maps from the inodes, but it looks for inodes only
	 * up to cg_initediblk: ffs_ialloc writes that one for real */
	if (ump->um_j != NULL)
		bdwrite_journal(bp);
	else
		bdwrite_lazy(bp);
}

/* frag-sized "block" helpers on the cg free map */
static int
isblock(struct fs *fs, uint8_t *map, daddr_t h)
{
	for (int i = 0; i < fs->fs_frag; i++)
		if (!isset(map, h * fs->fs_frag + i))
			return 0;
	return 1;
}

static void
setblock(struct fs *fs, uint8_t *map, daddr_t h)
{
	for (int i = 0; i < fs->fs_frag; i++)
		setbit(map, h * fs->fs_frag + i);
}

static void
clrblock(struct fs *fs, uint8_t *map, daddr_t h)
{
	for (int i = 0; i < fs->fs_frag; i++)
		clrbit(map, h * fs->fs_frag + i);
}

/*
 * Add cnt to fraglist[len] for every run of free fragments of length
 * len < fs_frag inside the block whose first fragment is at bno
 * (cg-relative).  Equivalent to OpenBSD's table-driven ffs_fragacct.
 */
static void
fragacct(struct fs *fs, uint8_t *map, daddr_t bno, uint32_t fraglist[], int cnt)
{
	int run = 0;

	for (int i = 0; i <= fs->fs_frag; i++) {
		if (i < fs->fs_frag && isset(map, bno + i)) {
			run++;
			continue;
		}
		if (run > 0 && run < fs->fs_frag)
			fraglist[run] += cnt;
		run = 0;
	}
}

static void
ffs_clusteracct(struct fs *fs, struct cg *cgp, daddr_t blkno, int cnt)
{
	int32_t *sump;
	int32_t *lp;
	u_char *freemapp, *mapp;
	int i, start, end, forw, back, map, bit;

	if (fs->fs_contigsumsize <= 0)
		return;
	freemapp = cg_clustersfree(cgp);
	sump = cg_clustersum(cgp);
	if (cnt > 0)
		setbit(freemapp, blkno);
	else
		clrbit(freemapp, blkno);
	start = blkno + 1;
	end = start + fs->fs_contigsumsize;
	if (end >= cgp->cg_nclusterblks)
		end = cgp->cg_nclusterblks;
	mapp = &freemapp[start / NBBY];
	map = *mapp++;
	bit = 1 << (start % NBBY);
	for (i = start; i < end; i++) {
		if ((map & bit) == 0)
			break;
		if ((i & (NBBY - 1)) != (NBBY - 1)) {
			bit <<= 1;
		} else {
			map = *mapp++;
			bit = 1;
		}
	}
	forw = i - start;
	start = blkno - 1;
	end = start - fs->fs_contigsumsize;
	if (end < 0)
		end = -1;
	mapp = &freemapp[start / NBBY];
	map = *mapp--;
	bit = 1 << (start % NBBY);
	for (i = start; i > end; i--) {
		if ((map & bit) == 0)
			break;
		if ((i & (NBBY - 1)) != 0) {
			bit >>= 1;
		} else {
			map = *mapp--;
			bit = 1 << (NBBY - 1);
		}
	}
	back = start - i;
	i = back + forw + 1;
	if (i > fs->fs_contigsumsize)
		i = fs->fs_contigsumsize;
	sump[i] += cnt;
	if (back > 0)
		sump[back] -= cnt;
	if (forw > 0)
		sump[forw] -= cnt;
	lp = &sump[fs->fs_contigsumsize];
	for (i = fs->fs_contigsumsize; i > 0; i--)
		if (*lp-- > 0)
			break;
	if (fs->fs_maxcluster)
		fs->fs_maxcluster[cgp->cg_cgx] = i;
}

/* ---- block / fragment allocation within one cg ---- */

static void
take_block(struct fs *fs, struct cg *cgp, daddr_t bno)
{
	uint8_t *map = cg_blksfree(cgp);
	int cg = cgp->cg_cgx;

	clrblock(fs, map, fragstoblks(fs, bno));
	ffs_clusteracct(fs, cgp, fragstoblks(fs, bno), -1);
	cgp->cg_cs.cs_nbfree--;
	fs->fs_cstotal.cs_nbfree--;
	fs->fs_cs(fs, cg).cs_nbfree--;
}

/*
 * For the searches: the free fragments of block h as bits, the first one
 * lowest, and the state of 8 blocks at once (only if a byte is a block, as
 * with the usual 8 fragments).  One bit at a time, unpacking an archive
 * spent more time looking here than on everything else.
 */
static inline unsigned
blockbits(struct fs *fs, const uint8_t *map, daddr_t h)
{
	daddr_t b = h * fs->fs_frag;

	return (map[b / NBBY] >> (b % NBBY)) & ((1U << fs->fs_frag) - 1);
}

static inline int
skip8(struct fs *fs, const uint8_t *map, daddr_t h, daddr_t nblks,
    uint64_t what)
{
	uint64_t w;

	if (fs->fs_frag != NBBY || h + 8 > nblks)
		return 0;
	memcpy(&w, map + h, sizeof(w));
	return w == what;
}

/* Allocate a full block in cg; returns cg-relative frag number or -1. */
static daddr_t
cg_alloc_block(struct fs *fs, struct cg *cgp, daddr_t pref)
{
	uint8_t *map = cg_blksfree(cgp);
	daddr_t nblks = fragstoblks(fs, cgp->cg_ndblk), start;

	if (cgp->cg_cs.cs_nbfree == 0)
		return -1;
	start = (pref >= 0 && pref < cgp->cg_ndblk) ? fragstoblks(fs, pref) :
	    fragstoblks(fs, cgp->cg_rotor);
	unsigned full = (1U << fs->fs_frag) - 1;
	for (daddr_t i = 0, h = start; i < nblks; i++, h++) {
		if (h >= nblks)
			h = 0;
		while (skip8(fs, map, h, nblks, 0) && i + 8 < nblks) {
			i += 8;
			if ((h += 8) >= nblks)
				h = 0;
		}
		if (blockbits(fs, map, h) == full) {
			daddr_t bno = blkstofrags(fs, h);
			take_block(fs, cgp, bno);
			cgp->cg_rotor = bno;
			return bno;
		}
	}
	return -1;
}

/* Allocate nfrags (< fs_frag) contiguous fragments; cg-relative or -1. */
static daddr_t
cg_alloc_frags(struct fs *fs, struct cg *cgp, int nfrags)
{
	uint8_t *map = cg_blksfree(cgp);
	daddr_t nblks = fragstoblks(fs, cgp->cg_ndblk);
	int cg = cgp->cg_cgx, have = 0;

	/* is there a free run >= nfrags in some partial block? */
	for (int i = nfrags; i < fs->fs_frag; i++)
		if (cgp->cg_frsum[i] > 0) {
			have = 1;
			break;
		}
	if (have) {
		/*
		 * From where the last search ended (cg_frotor), as FFS does.
		 * From block 0, a partial block far into the group cost a
		 * walk over the whole map, ~500 us, for every small write.
		 */
		daddr_t start = cgp->cg_frotor >= 0 &&
		    cgp->cg_frotor < cgp->cg_ndblk ?
		    fragstoblks(fs, cgp->cg_frotor) : 0;	/* disk data */

		unsigned full = (1U << fs->fs_frag) - 1;
		for (daddr_t n = 0, h = start; n < nblks; n++, h++) {
			if (h >= nblks)
				h = 0;
			while ((skip8(fs, map, h, nblks, 0) ||
			    skip8(fs, map, h, nblks, ~0ULL)) &&
			    n + 8 < nblks) {
				n += 8;
				if ((h += 8) >= nblks)
					h = 0;
			}
			daddr_t b0 = blkstofrags(fs, h);
			unsigned m = blockbits(fs, map, h);
			if (m == 0 || m == full)
				continue;
			/* a bit stays if nfrags in a row start there */
			for (int j = 1; j < nfrags; j++)
				m &= m >> 1;
			if (m != 0) {
				int i = __builtin_ctz(m);
				fragacct(fs, map, b0, cgp->cg_frsum, -1);
				for (int j = 0; j < nfrags; j++)
					clrbit(map, b0 + i + j);
				fragacct(fs, map, b0, cgp->cg_frsum, 1);
				cgp->cg_cs.cs_nffree -= nfrags;
				fs->fs_cstotal.cs_nffree -= nfrags;
				fs->fs_cs(fs, cg).cs_nffree -= nfrags;
				cgp->cg_frotor = b0;
				return b0 + i;
			}
		}
	}
	/* break up a full block: keep the head, free the tail */
	daddr_t bno = cg_alloc_block(fs, cgp, -1);
	if (bno < 0)
		return -1;
	for (int i = nfrags; i < fs->fs_frag; i++)
		setbit(map, bno + i);
	int left = fs->fs_frag - nfrags;
	cgp->cg_cs.cs_nffree += left;
	fs->fs_cstotal.cs_nffree += left;
	fs->fs_cs(fs, cg).cs_nffree += left;
	cgp->cg_frsum[left]++;
	cgp->cg_frotor = bno;	/* the tail is the next partial block */
	return bno;
}

/* Grow fragments in place from osize to nsize frags at bno, if free. */
static int
cg_extend_frags(struct fs *fs, struct cg *cgp, daddr_t bno, int ofr, int nfr)
{
	uint8_t *map = cg_blksfree(cgp);
	daddr_t b0 = blknum(fs, bno);
	int cg = cgp->cg_cgx;

	if (fragnum(fs, bno) + nfr > fs->fs_frag)
		return -1;
	for (int i = ofr; i < nfr; i++)
		if (!isset(map, bno + i))
			return -1;
	fragacct(fs, map, b0, cgp->cg_frsum, -1);
	for (int i = ofr; i < nfr; i++)
		clrbit(map, bno + i);
	fragacct(fs, map, b0, cgp->cg_frsum, 1);
	cgp->cg_cs.cs_nffree -= nfr - ofr;
	fs->fs_cstotal.cs_nffree -= nfr - ofr;
	fs->fs_cs(fs, cg).cs_nffree -= nfr - ofr;
	return 0;
}

/*
 * Allocate size bytes (one block, or fragments for a small file's
 * tail) near pref.  *bnp receives an fs fragment address.
 */
int
ffs_alloc(struct inode *ip, daddr_t lbn, daddr_t pref, int size, daddr_t *bnp)
{
	struct ffsmount *ump = ip->i_ump;
	struct fs *fs = ump->um_fs;
	int nfr = numfrags(fs, size), startcg, err;
	struct buf *bp;
	struct cg *cgp;

	if (ump->um_ronly)
		return EROFS;
	if (size == fs->fs_bsize && fs->fs_cstotal.cs_nbfree == 0)
		return ENOSPC;
	startcg = pref > 0 ? dtog(fs, pref) : ino_to_cg(fs, ip->i_number);
	for (int i = 0; i < fs->fs_ncg; i++) {
		int cg = (startcg + i) % fs->fs_ncg;
		if (fs->fs_cs(fs, cg).cs_nbfree == 0 &&
		    (nfr == fs->fs_frag || fs->fs_cs(fs, cg).cs_nffree < nfr))
			continue;
		if ((err = cg_read(ump, cg, &bp, &cgp)) != 0)
			return err;
		daddr_t rel = nfr == fs->fs_frag ?
		    cg_alloc_block(fs, cgp, pref > 0 && dtog(fs, pref) == cg ?
		    dtogd(fs, pref) : -1) : cg_alloc_frags(fs, cgp, nfr);
		if (rel < 0) {
			brelse(bp);
			continue;
		}
		cg_done(ump, bp, cgp);
		*bnp = cgbase(fs, cg) + rel;
		DIP(ip)->di_blocks += btodb(size);
		ip->i_flag |= IN_MODIFIED;
		return 0;
	}
	return ENOSPC;
}

/* Grow a fragment run (the last block) from osize to nsize bytes. */
int
ffs_realloccg(struct inode *ip, daddr_t lbn, daddr_t bprev, int osize,
    int nsize, daddr_t *bnp)
{
	struct ffsmount *ump = ip->i_ump;
	struct fs *fs = ump->um_fs;
	struct buf *bp, *obp, *nbp;
	struct cg *cgp;
	int err, cg = dtog(fs, bprev);

	/* the old data first: once the map says it is longer, it must be */
	if ((err = bread(ump->um_dev, fsbtodb(fs, bprev), osize, &obp)) != 0) {
		brelse(obp);
		return err;
	}
	if ((err = cg_read(ump, cg, &bp, &cgp)) != 0) {
		brelse(obp);
		return err;
	}
	if (cg_extend_frags(fs, cgp, dtogd(fs, bprev), numfrags(fs, osize),
	    numfrags(fs, nsize)) == 0) {
		cg_done(ump, bp, cgp);
		bgrow(obp, nsize);
		ffs_dwrite(ip, obp);
		DIP(ip)->di_blocks += btodb(nsize - osize);
		ip->i_flag |= IN_MODIFIED;
		*bnp = bprev;
		return 0;
	}
	brelse(bp);
	/* move: allocate the new size, copy, free the old run */
	daddr_t nb;
	if ((err = ffs_alloc(ip, lbn, bprev, nsize, &nb)) != 0) {
		brelse(obp);
		return err;
	}
	nbp = getblk(ump->um_dev, fsbtodb(fs, nb), nsize);
	memcpy(nbp->b_data, obp->b_data, osize);
	memset((char *)nbp->b_data + osize, 0, nsize - osize);
	BUF_SET(nbp, B_DONE);
	BUF_SET(obp, B_INVAL);
	brelse(obp);
	ffs_dwrite(ip, nbp);
	ffs_blkfree(ump, bprev, osize);
	DIP(ip)->di_blocks -= btodb(osize);
	*bnp = nb;
	return 0;
}

void
ffs_blkfree(struct ffsmount *ump, daddr_t bno, long size)
{
	struct fs *fs = ump->um_fs;
	int cg = dtog(fs, bno), nfr = numfrags(fs, size);
	struct buf *bp;
	struct cg *cgp;

	if (bno <= 0 || cg >= fs->fs_ncg)
		return;
	/* drop any cached copy so it can't be written back over new data */
	bdiscard(ump->um_dev, fsbtodb(fs, bno), size);
	if (ump->um_trimmed != NULL)
		ump->um_trimmed[cg] = 0;
	if (ffs_journal_free(ump, bno, size))
		return;
	if (cg_read(ump, cg, &bp, &cgp) != 0)
		return;
	uint8_t *map = cg_blksfree(cgp);
	daddr_t rel = dtogd(fs, bno);
	if (nfr == fs->fs_frag) {
		setblock(fs, map, fragstoblks(fs, rel));
		ffs_clusteracct(fs, cgp, fragstoblks(fs, rel), 1);
		cgp->cg_cs.cs_nbfree++;
		fs->fs_cstotal.cs_nbfree++;
		fs->fs_cs(fs, cg).cs_nbfree++;
	} else {
		daddr_t b0 = blknum(fs, rel);
		fragacct(fs, map, b0, cgp->cg_frsum, -1);
		for (int i = 0; i < nfr; i++)
			setbit(map, rel + i);
		cgp->cg_cs.cs_nffree += nfr;
		fs->fs_cstotal.cs_nffree += nfr;
		fs->fs_cs(fs, cg).cs_nffree += nfr;
		if (isblock(fs, map, fragstoblks(fs, b0))) {
			/* whole block free again: count it as a block */
			cgp->cg_cs.cs_nffree -= fs->fs_frag;
			fs->fs_cstotal.cs_nffree -= fs->fs_frag;
			fs->fs_cs(fs, cg).cs_nffree -= fs->fs_frag;
			ffs_clusteracct(fs, cgp, fragstoblks(fs, b0), 1);
			cgp->cg_cs.cs_nbfree++;
			fs->fs_cstotal.cs_nbfree++;
			fs->fs_cs(fs, cg).cs_nbfree++;
		} else
			fragacct(fs, map, b0, cgp->cg_frsum, 1);
	}
	cg_done(ump, bp, cgp);
}

/*
 * Tell the disk what is free in a group.  The caller holds the mount lock
 * for itself and has just written everything out: nothing is allocated or
 * freed meanwhile, and no inode on the disk still points to a block that is
 * free in memory, which a power cut would otherwise bring back empty.
 */
int
ffs_trimgroup(struct ffsmount *ump, struct fs_trim *t)
{
	const struct bdevsw *bs = bdevsw_lookup(ump->um_dev);
	struct fs *fs = ump->um_fs;
	struct buf *bp;
	struct cg *cgp;
	int err, first, end, run;

	if (bs == NULL || bs->d_discard == NULL)
		return EOPNOTSUPP;
	if (ump->um_trimmed == NULL)
		ump->um_trimmed = malloc(fs->fs_ncg, M_DEVBUF,
		    M_WAITOK | M_ZERO);
	if (ump->um_trimmed[t->group])
		return 0;
	if ((err = cg_read(ump, (int)t->group, &bp, &cgp)) != 0)
		return err;
	uint8_t *map = cg_blksfree(cgp);
	/* never its superblock, map and inodes, whatever the map says (what
	 * comes before them, 64 KiB, may be free: never mind) */
	first = (int)(cgdmin(fs, t->group) - cgbase(fs, t->group));
	end = MIN((int)cgp->cg_ndblk, fs->fs_fpg);
	for (int i = first; i < end && err == 0; i += run + 1) {
		for (run = 0; i + run < end && isset(map, i + run); run++)
			;
		if (run == 0 || (uint64_t)run * fs->fs_fsize < t->minbytes)
			continue;
		err = bs->d_discard(ump->um_dev,
		    fsbtodb(fs, cgbase(fs, t->group) + i),
		    fsbtodb(fs, (uint64_t)run));
		if (err == 0) {
			t->bytes += (uint64_t)run * fs->fs_fsize;
			t->runs++;
		}
	}
	brelse(bp);
	if (err == 0)
		ump->um_trimmed[t->group] = 1;
	return err;
}

/* ---- inodes ---- */

int
ffs_ialloc(struct inode *pip, mode_t mode, ino_t *inop)
{
	struct ffsmount *ump = pip->i_ump;
	struct fs *fs = ump->um_fs;
	int startcg = ino_to_cg(fs, pip->i_number), err;
	struct buf *bp;
	struct cg *cgp;

	if (fs->fs_cstotal.cs_nifree == 0)
		return ENOSPC;
	if (S_ISDIR(mode)) {
		/* spread directories: the group with the most free inodes */
		int64_t best = -1;
		for (int cg = 0; cg < fs->fs_ncg; cg++)
			if (fs->fs_cs(fs, cg).cs_nifree > best &&
			    fs->fs_cs(fs, cg).cs_nbfree > 0) {
				best = fs->fs_cs(fs, cg).cs_nifree;
				startcg = cg;
			}
	}
	for (int i = 0; i < fs->fs_ncg; i++) {
		int cg = (startcg + i) % fs->fs_ncg;
		if (fs->fs_cs(fs, cg).cs_nifree == 0)
			continue;
		if ((err = cg_read(ump, cg, &bp, &cgp)) != 0)
			return err;
		int newino = 0;
		uint8_t *used = cg_inosused(cgp);
		int found = -1;
		for (uint32_t k = 0; k < (uint32_t)fs->fs_ipg; k++) {
			uint32_t n = (cgp->cg_irotor + k) % fs->fs_ipg;
			if (cg == 0 && n < ROOTINO)
				continue;
			if (!isset(used, n)) {
				found = n;
				break;
			}
		}
		if (found < 0) {
			brelse(bp);
			continue;
		}
		/* FFS2: inode blocks past cg_initediblk are uninitialised */
		while ((uint32_t)found + INOPB(fs) > cgp->cg_initediblk &&
		    cgp->cg_initediblk < cgp->cg_ffs2_niblk) {
			ino_t first = cg * fs->fs_ipg + cgp->cg_initediblk;
			struct buf *ibp = getblk(ump->um_dev,
			    fsbtodb(fs, ino_to_fsba(fs, first)), fs->fs_bsize);
			memset(ibp->b_data, 0, fs->fs_bsize);
			struct ufs2_dinode *dp = ibp->b_data;
			for (int j = 0; j < INOPB(fs); j++) {
				arc4random_buf(&dp[j].di_gen, sizeof(int32_t));
				dp[j].di_gen &= 0x7fffffff;
				if (dp[j].di_gen == 0)
					dp[j].di_gen = 1;
			}
			BUF_SET(ibp, B_DONE);
			bwrite(ibp);
			cgp->cg_initediblk += INOPB(fs);
			newino = 1;
		}
		setbit(used, found);
		cgp->cg_irotor = found;
		cgp->cg_cs.cs_nifree--;
		fs->fs_cstotal.cs_nifree--;
		fs->fs_cs(fs, cg).cs_nifree--;
		if (S_ISDIR(mode)) {
			cgp->cg_cs.cs_ndir++;
			fs->fs_cstotal.cs_ndir++;
			fs->fs_cs(fs, cg).cs_ndir++;
		}
		if (newino) {
			ump->um_fs->fs_fmod = 1;
			ffs_mdwrite(ump, bp);
		} else
			cg_done(ump, bp, cgp);
		*inop = (ino_t)cg * fs->fs_ipg + found;
		return 0;
	}
	return ENOSPC;
}

void
ffs_ifree(struct ffsmount *ump, ino_t ino, mode_t mode)
{
	struct fs *fs = ump->um_fs;
	int cg = ino_to_cg(fs, ino);
	struct buf *bp;
	struct cg *cgp;

	if (cg_read(ump, cg, &bp, &cgp) != 0)
		return;
	uint32_t n = ino % fs->fs_ipg;
	if (!isset(cg_inosused(cgp), n)) {
		printf("ffs: freeing free inode %llu\n", (unsigned long long)ino);
		brelse(bp);
		return;
	}
	clrbit(cg_inosused(cgp), n);
	if (n < cgp->cg_irotor)
		cgp->cg_irotor = n;
	cgp->cg_cs.cs_nifree++;
	fs->fs_cstotal.cs_nifree++;
	fs->fs_cs(fs, cg).cs_nifree++;
	if (S_ISDIR(mode)) {
		cgp->cg_cs.cs_ndir--;
		fs->fs_cstotal.cs_ndir--;
		fs->fs_cs(fs, cg).cs_ndir--;
	}
	cg_done(ump, bp, cgp);
}
