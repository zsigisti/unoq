/*
 * unoq: the fast path of malloc(3), included by malloc.c.
 *
 * Chunks up to 2 KB come from 1 MB segments, cut into 8 KB slabs of one size
 * each.  A thread takes and returns chunks through a cache of its own, with
 * no lock; the cache and the slabs trade them in batches.  Everything else
 * (larger, aligned and concealed allocations) is OpenBSD's malloc as it was.
 *
 * What is kept of its checks:
 *  - bookkeeping lives in its own mappings between guard pages, never next
 *    to or inside chunks, so an overflow or a write after free cannot
 *    corrupt it;
 *  - every free finds the slab from the address and checks that it is the
 *    start of a chunk that is in use: double and bogus frees abort;
 *  - where chunks go is random: each batch (some 16) starts anywhere in its
 *    slab and goes up or down, taking every chunk or every other one, and a
 *    freed chunk comes back after a random number of allocations.
 * What is not:
 *  - each chunk at a place of its own, as OpenBSD has it.  Walking data
 *    allocated in order then misses the cache every time (Lua: 8% slower);
 *    this way the CPU's prefetcher follows, but what is next to a chunk is
 *    easier to guess;
 *  - freed memory is not filled, so a write to it goes unnoticed.
 *
 * Programs that talk to strangers do without it: they set malloc_options to
 * "q" or "S" (tools/build-userland.sh), and it is off in set-id programs and
 * whenever an option asks for more checking (C D F G J R S U).
 */

#define FM_MAX		2048
#define FM_SEGSHIFT	20
#define FM_SEGSIZE	(1UL << FM_SEGSHIFT)
#define FM_SLABSHIFT	13
#define FM_SLABSIZE	(1UL << FM_SLABSHIFT)
#define FM_SLABS	(FM_SEGSIZE / FM_SLABSIZE)
#define FM_VASHIFT	39			/* VM_MAXUSER_ADDRESS */
#define FM_NSEG		(1UL << (FM_VASHIFT - FM_SEGSHIFT))
#define FM_CLASSES	24
#define FM_CAP		32			/* chunks a cache holds, per size */
#define FM_LOW		8			/* refilled when down to these */
#define FM_DIRTY	64			/* free slabs kept with their memory,
						 * and a quarter of the heap */

/* the malloc locks past the pools'; taken in this order */
#define FM_LOCK_CLASS(c)	(16 + (int)(c) % 8)
#define FM_LOCK_SLABS		24
#define FM_LOCK_CACHES		25

struct fm_slab {
	struct fm_slab	*next, *prev;	/* its size's list, or the free list */
	char		*page;
	uint32_t	 inv;		/* 2^32 / size, rounded up */
	uint16_t	 size;		/* 0: not in use */
	uint16_t	 total;
	uint16_t	 nfree;		/* bits set */
	uint16_t	 class;
	uint64_t	 bits[FM_SLABSIZE / MALLOC_MINSIZE / 64]; /* free, not cached */
	uint8_t		 used[FM_SLABSIZE / MALLOC_MINSIZE];	/* the program has it */
};

struct fm_bin {
	uint32_t	 n;
	uint32_t	 cap;
	struct {
		void	*p;
		uint8_t	*used;
	}		 e[FM_CAP];
};

struct fm_cache {
	struct fm_cache	*next;		/* unused ones */
	u_int		 rpos;
	uint8_t		 rnd[256];
	struct fm_bin	 bin[FM_CLASSES];
};

struct fm {
	struct fm_slab	**seg;		/* by address: a segment's slabs */
	int		 mt;		/* there are, or were, threads */
	struct fm_slab	 lists[FM_CLASSES];	/* heads: slabs with free chunks */
	struct fm_slab	*freeslabs;	/* used before, memory and all */
	u_int		 nfreeslabs;
	u_int		 nseg;
	char		*spare;		/* a segment mapped, not yet used */
	struct fm_slab	*cur;		/* the newest segment ... */
	uint64_t	 fresh[FM_SLABS / 64];	/* ... and its untouched slabs */
	u_int		 nfresh;
	struct fm_cache	*caches;	/* of threads that ended */
	uint8_t		 class[FM_MAX / MALLOC_MINSIZE + 1];
	uint16_t	 size[FM_CLASSES];
	struct fm_cache	 main;		/* the first thread's */
};

static __dead void
fm_error(const char *func, char *msg, void *p)
{
	struct dir_info *d = mopts.malloc_pool[1];

	d->func = func;
	wrterror(d, msg, p);
}

/*
 * Memory for bookkeeping, a guard page on each side.  MAP_STACK keeps the
 * kernel from backing it with 2 MB pages: the tables are mostly holes.
 */
static void *
fm_map(size_t sz)
{
	char *p;

	sz = PAGEROUND(sz);
	p = MMAPNONE(sz + 2 * MALLOC_PAGESIZE, MAP_STACK);
	if (p == MAP_FAILED)
		return NULL;
	if (mprotect(p + MALLOC_PAGESIZE, sz, PROT_READ | PROT_WRITE) == -1) {
		munmap(p, sz + 2 * MALLOC_PAGESIZE);
		return NULL;
	}
	return p + MALLOC_PAGESIZE;
}

static inline u_int
fm_rnd(struct fm_cache *c)
{
	if (__predict_false(c->rpos >= sizeof(c->rnd))) {
		arc4random_buf(c->rnd, sizeof(c->rnd));
		c->rpos = 0;
	}
	return c->rnd[c->rpos++];
}

static void
fm_initcache(struct fm *f, struct fm_cache *c)
{
	u_int i;

	c->rpos = sizeof(c->rnd);
	for (i = 0; i < FM_CLASSES; i++)
		c->bin[i].cap = f->size[i] <= 512 ? FM_CAP : FM_CAP / 2;
}

/* called once, before mopts goes read-only; failure means: do without */
static struct fm *
fm_init(void)
{
	struct fm *f;
	u_int i, c, sz;

	if ((f = fm_map(sizeof(*f))) == NULL ||
	    (f->seg = fm_map(FM_NSEG * sizeof(f->seg[0]))) == NULL)
		return NULL;
	/* 16 32 48 64, then four to each doubling: bin_of() */
	for (c = 0, sz = MALLOC_MINSIZE; c < FM_CLASSES; c++) {
		f->size[c] = sz;
		f->lists[c].next = f->lists[c].prev = &f->lists[c];
		sz = bin_of(sz + 1);
		if (sz % MALLOC_MINSIZE)
			sz = _ALIGN(sz);
	}
	for (i = 0, c = 0; i <= FM_MAX / MALLOC_MINSIZE; i++) {
		while (f->size[c] < i * MALLOC_MINSIZE)
			c++;
		f->class[i] = c;
	}
	fm_initcache(f, &f->main);
	return f;
}

static inline struct fm_slab *
fm_find(struct fm *f, void *p)
{
	uintptr_t a = (uintptr_t)p;
	struct fm_slab *s;

	if (__predict_false(a >> FM_VASHIFT))
		return NULL;
	s = f->seg[a >> FM_SEGSHIFT];
	return s == NULL ? NULL : &s[(a >> FM_SLABSHIFT) & (FM_SLABS - 1)];
}

/* the chunk at p, which the program must own */
static inline uint8_t *
fm_chunk(struct fm_slab *s, void *p, const char *func)
{
	uint32_t off = (uintptr_t)p & (FM_SLABSIZE - 1);
	uint32_t i = ((uint64_t)off * s->inv) >> 32;

	if (__predict_false(i * s->size != off))
		fm_error(func, "modified chunk-pointer %p", p);
	if (__predict_false(!s->used[i]))
		fm_error(func, "bogus pointer (double free?) %p", p);
	return &s->used[i];
}

static struct fm_cache *
fm_newcache(struct fm *f, struct tib *tib)
{
	struct pthread *t = tib->tib_thread;
	struct fm_cache *c;

	if (t == NULL)
		return &f->main;
	if (tib->tib_thread_flags & TIB_THREAD_INITIAL_STACK)
		c = &f->main;
	else {
		_MALLOC_LOCK(FM_LOCK_CACHES);
		if ((c = f->caches) != NULL)
			f->caches = c->next;
		_MALLOC_UNLOCK(FM_LOCK_CACHES);
		if (c == NULL) {
			if ((c = fm_map(sizeof(*c))) == NULL)
				return NULL;
			fm_initcache(f, c);
		}
	}
	t->mcache = c;
	return c;
}

static inline struct fm_cache *
fm_getcache(struct fm *f)
{
	struct tib *tib;
	struct pthread *t;

	if (!f->mt)
		return &f->main;
	tib = TIB_GET();
	t = tib->tib_thread;
	if (__predict_true(t != NULL && t->mcache != NULL))
		return t->mcache;
	return fm_newcache(f, tib);
}

/* a random set bit among n, one of which is set */
static u_int
fm_pick(const uint64_t *bits, u_int n, u_int from)
{
	u_int w = from / 64, words = howmany(n, 64);
	uint64_t b = bits[w] >> (from % 64) << (from % 64);

	while (b == 0) {
		if (++w == words)
			w = 0;
		b = bits[w];
	}
	return w * 64 + __builtin_ctzll(b);
}

static struct fm_slab *
fm_newslab(struct fm *f, struct fm_cache *c, u_int class)
{
	struct fm_slab *s = NULL;
	u_int i;

	_MALLOC_LOCK(FM_LOCK_SLABS);
	if ((s = f->freeslabs) != NULL) {
		f->freeslabs = s->next;
		f->nfreeslabs--;
	} else {
		if (f->nfresh == 0) {
			char *p, *q;
			/* two at a time later on: 2 MB, one large page */
			size_t sz = f->nseg < 4 ? FM_SEGSIZE : 2 * FM_SEGSIZE;

			if ((q = f->spare) != NULL)
				f->spare = NULL;
			else {
				p = MMAP(2 * sz, 0);
				if (p == MAP_FAILED)
					goto out;
				q = (char *)(((uintptr_t)p + sz - 1) &
				    ~(sz - 1));
				if (q != p)
					munmap(p, q - p);
				if (q - p != (ptrdiff_t)sz)
					munmap(q + sz, sz - (q - p));
				if (sz > FM_SEGSIZE)
					f->spare = q + FM_SEGSIZE;
			}
			f->nseg++;
			s = (uintptr_t)q >> FM_VASHIFT ? NULL :
			    fm_map(FM_SLABS * sizeof(*s));
			if (s == NULL) {
				munmap(q, FM_SEGSIZE);
				goto out;
			}
			for (i = 0; i < FM_SLABS; i++)
				s[i].page = q + i * FM_SLABSIZE;
			__atomic_store_n(&f->seg[(uintptr_t)q >> FM_SEGSHIFT],
			    s, __ATOMIC_RELEASE);
			f->cur = s;
			f->nfresh = FM_SLABS;
			memset(f->fresh, 0xff, sizeof(f->fresh));
		}
		i = fm_pick(f->fresh, FM_SLABS, fm_rnd(c) % FM_SLABS);
		f->fresh[i / 64] &= ~(1ULL << (i % 64));
		f->nfresh--;
		s = &f->cur[i];
	}
	s->class = class;
	s->size = f->size[class];
	s->inv = (uint32_t)((1ULL << 32) / s->size) +
	    ((1ULL << 32) % s->size != 0);
	s->total = s->nfree = FM_SLABSIZE / s->size;
	memset(s->bits, 0, sizeof(s->bits));
	for (i = 0; i < s->total; i += 64)
		s->bits[i / 64] = s->total - i >= 64 ? ~0ULL :
		    (1ULL << (s->total - i)) - 1;
out:
	_MALLOC_UNLOCK(FM_LOCK_SLABS);
	return s;
}

/* a slab nobody has chunks of; FM_LOCK_CLASS held */
static void
fm_retire(struct fm *f, struct fm_slab *s)
{
	s->next->prev = s->prev;
	s->prev->next = s->next;
	s->size = 0;
	s->inv = 0;
	_MALLOC_LOCK(FM_LOCK_SLABS);
	/* give the memory back, keep the addresses */
	if (f->nfreeslabs >= FM_DIRTY + f->nseg * (FM_SLABS / 4))
		mmap(s->page, FM_SLABSIZE, PROT_READ | PROT_WRITE,
		    MAP_ANON | MAP_PRIVATE | MAP_FIXED, -1, 0);
	s->next = f->freeslabs;
	f->freeslabs = s;
	f->nfreeslabs++;
	_MALLOC_UNLOCK(FM_LOCK_SLABS);
}

static __attribute__((__noinline__)) void
fm_refill(struct fm *f, struct fm_cache *c, u_int class)
{
	struct fm_bin *b = &c->bin[class];
	struct fm_slab *head = &f->lists[class], *s;
	u_int i, r, want = b->cap / 2 + FM_LOW / 2;
	u_int pos = fm_rnd(c) << 8 | fm_rnd(c);
	int step = 1 + (fm_rnd(c) & 1);

	if (fm_rnd(c) & 1)
		step = -step;

	_MALLOC_LOCK(FM_LOCK_CLASS(class));
	while (b->n < want) {
		if ((s = head->next) == head) {
			if ((s = fm_newslab(f, c, class)) == NULL)
				break;
			s->next = s->prev = head;
			head->next = head->prev = s;
		}
		for (; b->n < want && s->nfree > 0; s->nfree--) {
			r = (pos % s->total + s->total + step) % s->total;
			pos = i = fm_pick(s->bits, s->total, r);
			s->bits[i / 64] &= ~(1ULL << (i % 64));
			b->e[b->n].p = s->page + i * s->size;
			b->e[b->n].used = &s->used[i];
			b->n++;
		}
		if (s->nfree == 0) {
			s->next->prev = s->prev;
			s->prev->next = s->next;
		}
	}
	_MALLOC_UNLOCK(FM_LOCK_CLASS(class));
}

/* give the k chunks longest in the cache back to their slabs */
static __attribute__((__noinline__)) void
fm_flush(struct fm *f, struct fm_cache *c, u_int class, u_int k)
{
	struct fm_bin *b = &c->bin[class];
	struct fm_slab *head = &f->lists[class], *s;
	u_int i, n;

	_MALLOC_LOCK(FM_LOCK_CLASS(class));
	for (n = 0; n < k; n++) {
		s = fm_find(f, b->e[n].p);
		i = b->e[n].used - s->used;
		s->bits[i / 64] |= 1ULL << (i % 64);
		if (s->nfree++ == 0) {
			/* either end, so reuse has no fixed order */
			struct fm_slab *a = fm_rnd(c) & 1 ? head : head->prev;

			s->prev = a;
			s->next = a->next;
			a->next->prev = s;
			a->next = s;
		}
		/* the only one stays, for the next allocation */
		if (s->nfree == s->total && s->next != s->prev)
			fm_retire(f, s);
	}
	_MALLOC_UNLOCK(FM_LOCK_CLASS(class));
	b->n -= k;
	memmove(b->e, b->e + k, b->n * sizeof(b->e[0]));
}

static inline void *
fm_malloc(struct fm *f, size_t size)
{
	u_int class = f->class[(size + MALLOC_MINSIZE - 1) / MALLOC_MINSIZE];
	struct fm_cache *c = fm_getcache(f);
	struct fm_bin *b;
	u_int n;

	if (__predict_false(c == NULL))
		goto nomem;
	b = &c->bin[class];
	if (__predict_false(b->n <= FM_LOW)) {
		fm_refill(f, c, class);
		if (b->n == 0)
			goto nomem;
	}
	n = --b->n;
	*b->e[n].used = 1;
	return b->e[n].p;
nomem:
	if (mopts.malloc_xmalloc)
		fm_error("malloc", "out of memory%.0p", NULL);
	errno = ENOMEM;
	return NULL;
}

static inline void
fm_free(struct fm *f, struct fm_slab *s, void *p, const char *func)
{
	uint8_t *used = fm_chunk(s, p, func);
	struct fm_cache *c = fm_getcache(f);
	struct fm_bin *b;
	u_int n, r;

	/* two threads may free it at the same time: one of them is wrong */
	if (!f->mt)
		*used = 0;
	else if (__atomic_exchange_n(used, 0, __ATOMIC_RELAXED) == 0)
		fm_error(func, "bogus pointer (double free?) %p", p);
	if (__predict_false(c == NULL))
		return;		/* no memory for a cache: lose the chunk */
	b = &c->bin[s->class];
	if (__predict_false(b->n >= b->cap))
		fm_flush(f, c, s->class, b->cap / 2);
	/* goes in the place of one of the last 8 or 16, which is next */
	n = b->n++;
	r = fm_rnd(c) & (n >= 16 ? 15 : 7);
	if (__predict_true(r < n)) {
		b->e[n] = b->e[n - 1 - r];
		n -= 1 + r;
	}
	b->e[n].p = p;
	b->e[n].used = used;
}

static void *
fm_realloc(struct fm *f, struct fm_slab *s, void *p, size_t newsz)
{
	size_t oldsz = s->size;
	void *q;

	fm_chunk(s, p, "realloc");
	if (newsz - 1 < FM_MAX && f->class[(newsz + MALLOC_MINSIZE - 1) /
	    MALLOC_MINSIZE] == s->class)
		return p;
	if ((q = malloc(newsz)) == NULL)
		return NULL;
	memcpy(q, p, oldsz < newsz ? oldsz : newsz);
	fm_free(f, s, p, "realloc");
	return q;
}

/* the last thing a thread does: its chunks are for the others now */
void
_malloc_thread_exit(void)
{
	struct fm *f = mopts.fast;
	struct pthread *t = TIB_GET()->tib_thread;
	struct fm_cache *c;
	u_int i;

	if (f == NULL || t == NULL || (c = t->mcache) == NULL)
		return;
	for (i = 0; i < FM_CLASSES; i++)
		if (c->bin[i].n > 0)
			fm_flush(f, c, i, c->bin[i].n);
	t->mcache = NULL;
	if (c == &f->main)
		return;		/* nobody else's */
	_MALLOC_LOCK(FM_LOCK_CACHES);
	c->next = f->caches;
	f->caches = c;
	_MALLOC_UNLOCK(FM_LOCK_CACHES);
}
