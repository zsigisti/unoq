/*
 * Name cache: (mount, directory inode, its generation, name) -> inode
 * number, or "not there" (negative entries make PATH searches cheap).
 *
 * Names are user-controlled, so buckets use the boot-seeded hassh64.
 * Entries live in a fixed array, recycled under nc_mtx with a second
 * chance for those that were used; nothing here sleeps.  A lookup takes no
 * lock: it walks the chain and then looks at nc_seq, which every change
 * moves on.  The file system keeps it right:
 * every directory change removes the affected name, and a lookup only
 * caches what it found if the directory
 * did not change while it slept on the disk (the caller checks a
 * per-directory change counter).
 */
#include <sys/systm.h>
#include <sys/queue.h>
#include <sys/hash.h>
#include <sys/namecache.h>
#include <sys/mutex.h>

#if defined(DIAGNOSTIC) || defined(QUEUE_MACRO_DEBUG)
#error LIST_REMOVE would leave a wild pointer for nc_lookup to follow
#endif

#define NC_ENTRIES	8192
#define NC_BUCKETS	8192		/* power of two */
#define NC_MAXWALK	32		/* without the lock */

struct ncentry {
	LIST_ENTRY(ncentry)	 nc_hash;
	TAILQ_ENTRY(ncentry)	 nc_lru;
	const void		*nc_mount;	/* NULL: free */
	uint64_t		 nc_dir;
	uint32_t		 nc_gen;
	uint64_t		 nc_ino;	/* 0: negative */
	uint8_t			 nc_len;
	uint8_t			 nc_used;	/* since it was last at the front */
	char			 nc_name[NC_NAMELEN];
};

static struct ncentry		 nc_pool[NC_ENTRIES];
static LIST_HEAD(, ncentry)	 nc_tab[NC_BUCKETS];
static TAILQ_HEAD(, ncentry)	 nc_lruq = TAILQ_HEAD_INITIALIZER(nc_lruq);
static int			 nc_inited;
static struct mutex		 nc_mtx = MUTEX_INITIALIZER_FLAGS(IPL_HIGH,
				    "namecache", 0);
static uint32_t			 nc_seq;	/* odd: being changed */

static void
nc_init(void)
{
	for (int i = 0; i < NC_ENTRIES; i++)
		TAILQ_INSERT_TAIL(&nc_lruq, &nc_pool[i], nc_lru);
	nc_inited = 1;
}

/* Around every change, nc_mtx held. */
static void
nc_change(void)
{
	__atomic_store_n(&nc_seq, nc_seq + 1, __ATOMIC_RELAXED);
	__atomic_thread_fence(__ATOMIC_RELEASE);
}

static void
nc_changed(void)
{
	__atomic_store_n(&nc_seq, nc_seq + 1, __ATOMIC_RELEASE);
}

static unsigned
nc_bucket(const void *mp, uint64_t dir, uint32_t gen, const char *name,
    size_t len)
{
	struct {
		const void *mp;
		uint64_t dir;
		uint32_t gen, len;
		char name[NC_NAMELEN];
	} key;

	key.mp = mp;
	key.dir = dir;
	key.gen = gen;
	key.len = (uint32_t)len;
	memcpy(key.name, name, len);
	return (unsigned)khash(&key, offsetof(__typeof__(key), name) + len) &
	    (NC_BUCKETS - 1);
}

static struct ncentry *
nc_find(unsigned b, const void *mp, uint64_t dir, uint32_t gen,
    const char *name, size_t len, int max)
{
	struct ncentry *e;

	LIST_FOREACH(e, &nc_tab[b], nc_hash) {
		if (e->nc_mount == mp && e->nc_dir == dir && e->nc_gen == gen &&
		    e->nc_len == len && memcmp(e->nc_name, name, len) == 0)
			return e;
		if (--max == 0)
			break;
	}
	return NULL;
}

/* 1: hit (*ino = 0 for a cached "not there"), 0: miss */
int
nc_lookup(const void *mp, uint64_t dir, uint32_t gen, const char *name,
    size_t len, uint64_t *ino)
{
	struct ncentry *e;
	uint32_t seq;
	unsigned b;
	uint64_t i = 0;

	if (!nc_inited || len == 0 || len > NC_NAMELEN)
		return 0;
	b = nc_bucket(mp, dir, gen, name, len);
	/* what we read may be half changed, but never points out of nc_pool */
	seq = __atomic_load_n(&nc_seq, __ATOMIC_ACQUIRE);
	if (!(seq & 1)) {
		e = nc_find(b, mp, dir, gen, name, len, NC_MAXWALK);
		if (e != NULL)
			i = __atomic_load_n(&e->nc_ino, __ATOMIC_RELAXED);
		__atomic_thread_fence(__ATOMIC_ACQUIRE);
		if (__atomic_load_n(&nc_seq, __ATOMIC_RELAXED) == seq)
			goto out;
	}
	mtx_enter(&nc_mtx);
	if ((e = nc_find(b, mp, dir, gen, name, len, 0)) != NULL)
		i = e->nc_ino;
	mtx_leave(&nc_mtx);
out:
	if (e == NULL)
		return 0;
	if (!e->nc_used)
		e->nc_used = 1;		/* only a hint: whoever's it is now */
	*ino = i;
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
	b = nc_bucket(mp, dir, gen, name, len);
	mtx_enter(&nc_mtx);
	nc_change();
	if (!nc_inited)
		nc_init();
	if ((e = nc_find(b, mp, dir, gen, name, len, 0)) != NULL) {
		e->nc_ino = ino;
		nc_changed();
		mtx_leave(&nc_mtx);
		return;
	}
	/* the first that nobody has used since it was here last */
	for (int look = 0; (e = TAILQ_FIRST(&nc_lruq))->nc_used && look < 32;
	    look++) {
		e->nc_used = 0;
		TAILQ_REMOVE(&nc_lruq, e, nc_lru);
		TAILQ_INSERT_TAIL(&nc_lruq, e, nc_lru);
	}
	TAILQ_REMOVE(&nc_lruq, e, nc_lru);
	if (e->nc_mount)
		LIST_REMOVE(e, nc_hash);
	e->nc_mount = mp;
	e->nc_dir = dir;
	e->nc_gen = gen;
	e->nc_ino = ino;
	e->nc_len = (uint8_t)len;
	memcpy(e->nc_name, name, len);
	e->nc_used = 0;
	LIST_INSERT_HEAD(&nc_tab[b], e, nc_hash);
	TAILQ_INSERT_TAIL(&nc_lruq, e, nc_lru);
	nc_changed();
	mtx_leave(&nc_mtx);
}

static void
nc_free(struct ncentry *e)
{
	LIST_REMOVE(e, nc_hash);
	e->nc_mount = NULL;
	e->nc_used = 0;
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
	b = nc_bucket(mp, dir, gen, name, len);
	mtx_enter(&nc_mtx);
	if ((e = nc_find(b, mp, dir, gen, name, len, 0)) != NULL) {
		nc_change();
		nc_free(e);
		nc_changed();
	}
	mtx_leave(&nc_mtx);
}

/*
 * Everything of one mount.  A removed directory needs nothing like it: its
 * inode gets another generation before it is used again, so what is left of
 * its names never matches and is recycled in time.
 */
void
nc_purge(const void *mp)
{
	if (!nc_inited)
		return;
	mtx_enter(&nc_mtx);
	nc_change();
	for (int i = 0; i < NC_ENTRIES; i++) {
		struct ncentry *e = &nc_pool[i];
		if (e->nc_mount == mp)
			nc_free(e);
	}
	nc_changed();
	mtx_leave(&nc_mtx);
}
