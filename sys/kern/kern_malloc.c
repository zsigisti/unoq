/*
 * Kernel malloc: power-of-two buckets (32 B .. 2 KiB) carved from pages,
 * larger requests straight from the buddy allocator.  A 16-byte header
 * records the size class so free() does not need the caller's size.
 *
 * Accounting for leak hunting (kmemstat(8), docs/leak-audit.md): every
 * allocation is charged to its call site (the return address into the
 * caller of malloc/mallocarray), kept in a small open-addressed table;
 * the header holds the site's index so free() can uncharge it.  Bucket
 * pages are never given back to the page allocator, so "carved" is a
 * high-water mark, not a leak.
 *
 * Guards: the unused bytes behind an object (up to 8) hold a pattern that
 * free() checks, so writing past the end panics at the free, with the
 * place the object came from.  A second free() is told apart from a wild
 * pointer.  The boot option "mcheck" also fills freed bucket objects and
 * checks them when they are handed out again (use after free); that costs
 * time, so it is for testing.  "mcheck=overflow", "=uaf" and "=double"
 * commit the bug once, to see it caught.
 */
#include <sys/systm.h>
#include <sys/malloc.h>
#include <sys/proc.h>
#include <sys/lock.h>
#include <machine/bootinfo.h>
#include <uvm/uvm_page.h>

#define MINSHIFT	5
#define MAXSHIFT	11
#define HDR		16
#define MAGIC		0x6b6d616c

struct hdr {
	uint32_t	magic;
	uint16_t	shift;		/* bucket, or 0x100+order for pages */
	uint16_t	site;		/* index into sites[] */
	uint64_t	size;
};

struct freeobj { struct freeobj *next; };

#define GUARD		8		/* bytes behind the object, at most */
#define GUARD_BYTE	0xa5
#define FREED_BYTE	0xdf
#define FREED_SIZE	0x6672656564206f62ULL	/* hdr.size of a freed object */
static int		 mcheck;

static struct freeobj	*bucket[MAXSHIFT + 1];
static struct spinlock	 mlock;
static size_t		 inuse;		/* bucket bytes handed out */
static size_t		 carved[MAXSHIFT + 1];	/* pages cut into buckets */
static size_t		 nfreeobj[MAXSHIFT + 1];	/* objects on bucket[] */
static size_t		 large_bytes, large_count;	/* page-sized ones */

#define NSITES		1024		/* power of two; 0 = table full */
static struct malloc_site sites[NSITES];
static unsigned		 nsites_used;

/* find or add the site for return address ra; mlock held */
static unsigned
site_index(uintptr_t ra)
{
	unsigned i = (unsigned)((ra >> 2) * 0x9E3779B1u) & (NSITES - 1);

	for (unsigned n = 0; n < NSITES; n++, i = (i + 1) & (NSITES - 1)) {
		if (i == 0)
			continue;	/* slot 0 is the overflow bin */
		if (sites[i].ms_ra == ra)
			return i;
		if (sites[i].ms_ra == 0) {
			if (nsites_used >= NSITES * 3 / 4)
				break;
			sites[i].ms_ra = ra;
			nsites_used++;
			return i;
		}
	}
	return 0;
}

static void
site_charge(struct hdr *h, uintptr_t ra, size_t bytes)
{
	unsigned i = site_index(ra);
	struct malloc_site *ms = &sites[i];

	h->site = (uint16_t)i;
	ms->ms_count++;
	ms->ms_bytes += bytes;
	ms->ms_calls++;
	if (ms->ms_count > ms->ms_peak)
		ms->ms_peak = ms->ms_count;
}

static void
site_uncharge(struct hdr *h, size_t bytes)
{
	struct malloc_site *ms = &sites[h->site < NSITES ? h->site : 0];

	ms->ms_count--;
	ms->ms_bytes -= bytes;
}
extern int uvm_freewait;	/* woken when pages may be free again */

/*
 * Pages for the kernel may use the pagedaemon's reserve, so this is the
 * plain allocator plus a wait for frees before giving up (M_NOWAIT
 * callers get one immediate try, as before).
 */
static paddr_t
kmem_pages(int order, int flags)
{
	paddr_t pa;

	for (int t = 0; t < 100; t++) {
		if ((pa = uvm_pages_alloc(order, 0)) != 0)
			return pa;
		if ((flags & M_NOWAIT) || !uvm_page_ready())
			break;
		tsleep(&uvm_freewait, 0, "kmwait", hz / 10);
	}
	return 0;
}

static int
order_for(size_t n)
{
	int o = 0;
	while ((PAGE_SIZE << o) < n)
		o++;
	return o;
}

/* the bytes h really has, header included */
static size_t
real_size(struct hdr *h)
{
	return h->shift >= 0x100 ? (size_t)PAGE_SIZE << (h->shift - 0x100) :
	    (size_t)1 << h->shift;
}

static size_t
guard_len(struct hdr *h)
{
	return MIN(GUARD, real_size(h) - HDR - h->size);
}

static void
guard_check(struct hdr *h)
{
	uint8_t *g = (uint8_t *)(h + 1) + h->size;

	for (size_t i = 0, n = guard_len(h); i < n; i++)
		if (g[i] != GUARD_BYTE)
			panic("free: %zu bytes at %p from %#lx: written %zu "
			    "past the end (%#x)", (size_t)h->size, h + 1,
			    (unsigned long)sites[h->site < NSITES ?
			    h->site : 0].ms_ra, i + 1, g[i]);
}

/* mcheck: a free bucket object still holds what free() put there */
static void
freed_check(struct hdr *h, size_t size)
{
	uint8_t *b = (uint8_t *)(h + 1);

	for (size_t i = 0; i < size - HDR; i++)
		if (b[i] != FREED_BYTE)
			panic("malloc: free %zu-byte object %p was written "
			    "at %zu (%#x)", size, b, i, b[i]);
}

static void *malloc_site(size_t, int, uintptr_t);

/* boot option mcheck[=overflow|uaf|double] */
void
malloc_debug_init(void)
{
	const char *o = cmdline_get("mcheck");
	volatile uint8_t *p;

	if (o == NULL)
		return;
	mcheck = 1;
	printf("malloc: mcheck on, freed memory is checked\n");
	if (strcmp(o, "overflow") == 0) {
		p = malloc(100, M_TEMP, M_WAITOK);
		p[100] = 1;
		free((void *)p, M_TEMP, 100);
	} else if (strcmp(o, "uaf") == 0) {
		p = malloc(100, M_TEMP, M_WAITOK);
		free((void *)p, M_TEMP, 100);
		p[10] = 1;
		p = malloc(100, M_TEMP, M_WAITOK);
	} else if (strcmp(o, "double") == 0) {
		p = malloc(100, M_TEMP, M_WAITOK);
		free((void *)p, M_TEMP, 100);
		free((void *)p, M_TEMP, 100);
	} else
		return;
	printf("malloc: mcheck=%s was NOT caught\n", o);
}

void *
malloc(size_t size, int type, int flags)
{
	(void)type;
	return malloc_site(size, flags, (uintptr_t)__builtin_return_address(0));
}

static void *
malloc_site(size_t size, int flags, uintptr_t ra)
{
	size_t need = size + HDR;
	struct hdr *h;

	if (need <= (1U << MAXSHIFT)) {
		int s = MINSHIFT;
		while ((1U << s) < need)
			s++;
		spin_lock(&mlock);
		if (bucket[s] == NULL) {
			paddr_t npa;

			/* the wait may sleep: don't hold mlock across it */
			spin_unlock(&mlock);
			npa = kmem_pages(0, flags);
			if (npa == 0) {
				if (flags & (M_NOWAIT | M_CANFAIL))
					return NULL;
				panic("malloc: out of memory");
			}
			spin_lock(&mlock);
			/*
			 * Carve unconditionally: another thread may have
			 * refilled the bucket while we slept, and extra free
			 * objects are harmless.
			 */
			char *pg = (char *)PHYS_TO_DMAP(npa);
			for (size_t o = 0; o < PAGE_SIZE; o += 1U << s) {
				struct freeobj *f = (struct freeobj *)(pg + o);
				f->next = bucket[s];
				((struct hdr *)f)->size = 0;
				bucket[s] = f;
				nfreeobj[s]++;
			}
			carved[s]++;
		}
		h = (struct hdr *)bucket[s];
		bucket[s] = bucket[s]->next;
		nfreeobj[s]--;
		inuse += 1U << s;
		h->shift = (uint16_t)s;
		site_charge(h, ra, 1U << s);
		spin_unlock(&mlock);
		if (mcheck && h->size == FREED_SIZE)
			freed_check(h, 1U << s);
	} else {
		int o = order_for(need);
		paddr_t pa = kmem_pages(o, flags);
		if (pa == 0) {
			if (flags & (M_NOWAIT | M_CANFAIL))
				return NULL;
			panic("malloc: out of memory (%zu bytes)", size);
		}
		h = (struct hdr *)PHYS_TO_DMAP(pa);
		h->shift = (uint16_t)(0x100 + o);
		spin_lock(&mlock);
		large_bytes += PAGE_SIZE << o;
		large_count++;
		site_charge(h, ra, PAGE_SIZE << o);
		spin_unlock(&mlock);
	}
	h->magic = MAGIC;
	h->size = size;
	memset((char *)(h + 1) + size, GUARD_BYTE, guard_len(h));
	if (flags & M_ZERO)
		memset(h + 1, 0, size);
	return h + 1;
}

void *
mallocarray(size_t n, size_t sz, int type, int flags)
{
	(void)type;
	if (sz && n > ((size_t)-1) / sz)
		panic("mallocarray overflow");
	return malloc_site(n * sz, flags,
	    (uintptr_t)__builtin_return_address(0));
}

void
free(void *p, int type, size_t size)
{
	struct hdr *h;
	(void)type;
	(void)size;

	if (p == NULL)
		return;
	h = (struct hdr *)p - 1;
	if (h->magic != MAGIC)
		panic(h->size == FREED_SIZE ? "free: %p is free already" :
		    "free: bad pointer %p", p);
	guard_check(h);
	h->magic = 0;
	if (h->shift >= 0x100) {
		int o = h->shift - 0x100;

		spin_lock(&mlock);
		large_bytes -= PAGE_SIZE << o;
		large_count--;
		site_uncharge(h, PAGE_SIZE << o);
		spin_unlock(&mlock);
		uvm_pages_free(DMAP_TO_PHYS((vaddr_t)h), o);
		return;
	}
	spin_lock(&mlock);
	int s = h->shift;
	h->size = FREED_SIZE;
	if (mcheck)
		memset(h + 1, FREED_BYTE, (1U << s) - HDR);
	inuse -= 1U << s;
	site_uncharge(h, 1U << s);
	struct freeobj *f = (struct freeobj *)h;
	f->next = bucket[s];
	bucket[s] = f;
	nfreeobj[s]++;
	spin_unlock(&mlock);
}

size_t
malloc_inuse(void)
{
	return inuse;
}

/* totals for kmemstat; consistent snapshot under mlock */
void
malloc_stats(struct malloc_stats *st)
{
	spin_lock(&mlock);
	st->mst_inuse = inuse;
	st->mst_large_bytes = large_bytes;
	st->mst_large_count = large_count;
	st->mst_nsites = nsites_used;
	for (int s = MINSHIFT; s <= MAXSHIFT; s++) {
		st->mst_bucket[s - MINSHIFT].mb_size = 1U << s;
		st->mst_bucket[s - MINSHIFT].mb_pages = carved[s];
		st->mst_bucket[s - MINSHIFT].mb_free = nfreeobj[s];
	}
	spin_unlock(&mlock);
}

/*
 * Copy up to max sites with live allocations (or any calls when all is
 * set) into out; returns how many were copied.  Index 0 is the bin for
 * call sites that did not fit the table (ms_ra 0).
 */
int
malloc_sites(struct malloc_site *out, int max, int all)
{
	int n = 0;

	spin_lock(&mlock);
	for (int i = 0; i < NSITES && n < max; i++) {
		if (sites[i].ms_calls == 0)
			continue;
		if (!all && sites[i].ms_count == 0)
			continue;
		out[n++] = sites[i];
	}
	spin_unlock(&mlock);
	return n;
}
