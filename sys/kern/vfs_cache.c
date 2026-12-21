/*
 * Name cache: (mount, directory inode, its generation, name) -> inode
 * number, or "not there" (negative entries make PATH searches cheap).
 *
 * Names are user-controlled, so buckets use the boot-seeded hassh64.
 * Entries live in a fixed array recycled in LRU order under nc_mtx;
 * nothing here sleeps.  The file system keeps it right:
 * every directory change removes the affected name (or the whole
 * directory), and a lookup only caches what it found if the directory
 * did not change while it slept on the disk (the caller checks a
 * per-directory change counter).
 */
#include <sys/systm.h>
#include <sys/queue.h>
#include <sys/hash.h>
#include <sys/namecache.h>
#include <sys/mutex.h>

#define NC_ENTRIES	4096
#define NC_BUCKETS	2048		/* power of two */

struct ncentry {
	LIST_ENTRY(ncentry)	 nc_hash;
	TAILQ_ENTRY(ncentry)	 nc_lru;
	const void		*nc_mount;	/* NULL: free */
	uint64_t		 nc_dir;
	uint32_t		 nc_gen;
	uint64_t		 nc_ino;	/* 0: negative */
	uint8_t			 nc_len;
	char			 nc_name[NC_NAMELEN];
};

static struct ncentry		 nc_pool[NC_ENTRIES];
static LIST_HEAD(, ncentry)	 nc_tab[NC_BUCKETS];
static TAILQ_HEAD(, ncentry)	 nc_lruq = TAILQ_HEAD_INITIALIZER(nc_lruq);
static int			 nc_inited;
static struct mutex		 nc_mtx = MUTEX_INITIALIZER_FLAGS(IPL_HIGH,
				    "namecache", 0);
struct ncstats			 ncstats;

static void
nc_init(void)
{
	for (int i = 0; i < NC_ENTRIES; i++)
		TAILQ_INSERT_TAIL(&nc_lruq, &nc_pool[i], nc_lru);
	nc_inited = 1;
}

static struct ncentry *
nc_find(const void *mp, uint64_t dir, uint32_t gen, const char *name,
    size_t len, unsigned *bucket)
{
	struct {
		const void *mp;
		uint64_t dir;
		uint32_t gen, len;
		char name[NC_NAMELEN];
	} key;
	struct ncentry *e;

	memset(&key, 0, sizeof(key));
	key.mp = mp;
	key.dir = dir;
	key.gen = gen;
	key.len = (uint32_t)len;
	memcpy(key.name, name, len);
	*bucket = (unsigned)khash(&key, offsetof(__typeof__(key), name) + len) &
	    (NC_BUCKETS - 1);
	LIST_FOREACH(e, &nc_tab[*bucket], nc_hash)
		if (e->nc_mount == mp && e->nc_dir == dir && e->nc_gen == gen &&
		    e->nc_len == len && memcmp(e->nc_name, name, len) == 0)
			return e;
	return NULL;
}

/* 1: hit (*ino = 0 for a cached "not there"), 0: miss */
int
nc_lookup(const void *mp, uint64_t dir, uint32_t gen, const char *name,
    size_t len, uint64_t *ino)
{
	struct ncentry *e;
	unsigned b;

	if (!nc_inited || len == 0 || len > NC_NAMELEN) {
		ncstats.ncs_long++;
		return 0;
	}
	mtx_enter(&nc_mtx);
	if ((e = nc_find(mp, dir, gen, name, len, &b)) == NULL) {
		ncstats.ncs_miss++;
		mtx_leave(&nc_mtx);
		return 0;
	}
	TAILQ_REMOVE(&nc_lruq, e, nc_lru);
	TAILQ_INSERT_TAIL(&nc_lruq, e, nc_lru);
	*ino = e->nc_ino;
	if (e->nc_ino)
		ncstats.ncs_goodhits++;
	else
		ncstats.ncs_neghits++;
	mtx_leave(&nc_mtx);
	return 1;
}

void
nc_enter(const void *mp, uint64_t dir, uint32_t gen, const char *name,
    size_t len, uint64_t ino)
{
	struct ncentry *e;
	unsigned b;

	if (len == 0 || len > NC_NAMELEN)
		return;
	mtx_enter(&nc_mtx);
	if (!nc_inited)
		nc_init();
	if ((e = nc_find(mp, dir, gen, name, len, &b)) != NULL) {
		e->nc_ino = ino;
		mtx_leave(&nc_mtx);
		return;
	}
	e = TAILQ_FIRST(&nc_lruq);		/* least recently used */
	TAILQ_REMOVE(&nc_lruq, e, nc_lru);
	if (e->nc_mount)
		LIST_REMOVE(e, nc_hash);
	e->nc_mount = mp;
	e->nc_dir = dir;
	e->nc_gen = gen;
	e->nc_ino = ino;
	e->nc_len = (uint8_t)len;
	memcpy(e->nc_name, name, len);
	LIST_INSERT_HEAD(&nc_tab[b], e, nc_hash);
	TAILQ_INSERT_TAIL(&nc_lruq, e, nc_lru);
	mtx_leave(&nc_mtx);
}

static void
nc_free(struct ncentry *e)
{
	LIST_REMOVE(e, nc_hash);
	e->nc_mount = NULL;
	TAILQ_REMOVE(&nc_lruq, e, nc_lru);
	TAILQ_INSERT_HEAD(&nc_lruq, e, nc_lru);	/* reused first */
}

/* A name in dir was added, removed or now points elsewhere. */
void
nc_remove(const void *mp, uint64_t dir, uint32_t gen, const char *name,
    size_t len)
{
	struct ncentry *e;
	unsigned b;

	if (!nc_inited || len == 0 || len > NC_NAMELEN)
		return;
	mtx_enter(&nc_mtx);
	if ((e = nc_find(mp, dir, gen, name, len, &b)) != NULL)
		nc_free(e);
	mtx_leave(&nc_mtx);
}

/* Everything in one directory (dir freed), or one mount (dir == 0). */
void
nc_purge(const void *mp, uint64_t dir)
{
	if (!nc_inited)
		return;
	mtx_enter(&nc_mtx);
	for (int i = 0; i < NC_ENTRIES; i++) {
		struct ncentry *e = &nc_pool[i];
		if (e->nc_mount == mp && (dir == 0 || e->nc_dir == dir))
			nc_free(e);
	}
	mtx_leave(&nc_mtx);
}
