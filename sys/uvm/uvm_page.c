/*
 * Physical page allocator: a binary buddy over one vm_page array that
 * spans all usable RAM.  Frames carry a reference count so the VM layer
 * can share them copy-on-write after fork().
 */
#include <sys/systm.h>
#include <machine/bootinfo.h>
#include <machine/cpufunc.h>
#include <machine/pmap.h>
#include <uvm/uvm_page.h>
#include <uvm/uvm_swap.h>
#include <sys/lock.h>
#include <sys/proc.h>

#define MAXORDER	10		/* 4 MiB */
#define NIL		0xffffffffU

static struct vm_page	*pages;
static paddr_t		 pbase;
static size_t		 npages;
int			 physmem;	/* pages of RAM we manage, as OpenBSD names it */
static uint32_t		 freelist[MAXORDER + 1];
static size_t		 nfree, ntotal;
static int		 ready;
static struct spinlock	 pglock;

static struct { paddr_t pa; size_t len; } reserved[64];
static int nreserved;
extern int uvm_freewait;	/* woken when pages may be free again */

void
uvm_reserve(paddr_t pa, size_t len)
{
	if (nreserved < (int)nitems(reserved)) {
		reserved[nreserved].pa = trunc_page(pa);
		reserved[nreserved].len = round_page(pa + len) - trunc_page(pa);
		nreserved++;
	}
}

static int
is_reserved(paddr_t pa)
{
	for (int i = 0; i < nreserved; i++)
		if (pa >= reserved[i].pa && pa < reserved[i].pa +
		    reserved[i].len)
			return 1;
	return 0;
}

int
uvm_page_ready(void)
{
	return ready;
}

struct vm_page *
PHYS_TO_VM_PAGE(paddr_t pa)
{
	if (pa < pbase || pa >= pbase + ptoa(npages))
		return NULL;
	return &pages[atop(pa - pbase)];
}

static void
fl_remove(uint32_t i, int order)
{
	struct vm_page *p = &pages[i];

	if (p->prev != NIL)
		pages[p->prev].next = p->next;
	else
		freelist[order] = p->next;
	if (p->next != NIL)
		pages[p->next].prev = p->prev;
	p->flags &= ~PG_FREE;
}

static void
fl_insert(uint32_t i, int order)
{
	struct vm_page *p = &pages[i];

	p->order = order;
	p->flags = PG_FREE | PG_HEAD;
	p->prev = NIL;
	p->next = freelist[order];
	if (p->next != NIL)
		pages[p->next].prev = i;
	freelist[order] = i;
}

static void
free_block(uint32_t i, int order)
{
	while (order < MAXORDER) {
		uint32_t buddy = i ^ (1U << order);
		if (buddy >= npages || !(pages[buddy].flags & PG_FREE) ||
		    pages[buddy].order != order)
			break;
		fl_remove(buddy, order);
		pages[buddy].flags = 0;
		i &= ~(1U << order);
		order++;
	}
	fl_insert(i, order);
}

void
uvm_page_init(struct bootinfo *bi)
{
	paddr_t lo = ~0ULL, hi = 0;
	size_t arrsz;
	paddr_t arrpa = 0;

	for (unsigned i = 0; i < bi->bi_nmem; i++) {
		struct bi_mem *m = &bi->bi_mem[i];
		if (m->type == BI_MEM_RESERVED)
			continue;
		if (m->start < lo)
			lo = m->start;
		if (m->start + m->size > hi)
			hi = m->start + m->size;
	}
	pbase = lo & ~((PAGE_SIZE << MAXORDER) - 1);
	npages = atop(hi - pbase);
	physmem = npages;
	arrsz = round_page(npages * sizeof(struct vm_page));

	/* carve the array out of the largest free region's top */
	for (unsigned i = 0; i < bi->bi_nmem; i++) {
		struct bi_mem *m = &bi->bi_mem[i];
		if (m->type != BI_MEM_FREE || m->size < arrsz + PAGE_SIZE)
			continue;
		paddr_t cand = trunc_page(m->start + m->size - arrsz);
		int clash = 0;
		for (paddr_t p = cand; p < cand + arrsz; p += PAGE_SIZE)
			if (is_reserved(p)) {
				clash = 1;
				break;
			}
		if (!clash) {
			arrpa = cand;
			break;
		}
	}
	if (arrpa == 0)
		panic("uvm_page_init: no room for page array");
	uvm_reserve(arrpa, arrsz);
	pages = (struct vm_page *)PHYS_TO_DMAP(arrpa);
	memset(pages, 0, arrsz);
	for (int o = 0; o <= MAXORDER; o++)
		freelist[o] = NIL;

	for (unsigned i = 0; i < bi->bi_nmem; i++) {
		struct bi_mem *m = &bi->bi_mem[i];
		if (m->type != BI_MEM_FREE)
			continue;
		for (paddr_t pa = round_page(m->start);
		    pa + PAGE_SIZE <= m->start + m->size; pa += PAGE_SIZE) {
			if (is_reserved(pa))
				continue;
			free_block((uint32_t)atop(pa - pbase), 0);
			nfree++;
		}
	}
	ntotal = nfree;
	ready = 1;
}

/*
 * While a block is out, its first page's `prev' says who took it: the low
 * 32 bits of the caller's address (the kernel is smaller than 4 GiB).
 */
static paddr_t
pages_alloc(int order, int flags, void *ra)
{
	uint32_t i = NIL;
	int o;

	spin_lock(&pglock);
	for (o = order; o <= MAXORDER; o++)
		if ((i = freelist[o]) != NIL)
			break;
	if (i == NIL) {
		spin_unlock(&pglock);
		return 0;
	}
	fl_remove(i, o);
	while (o > order) {
		o--;
		fl_insert(i + (1U << o), o);
	}
	pages[i].flags = PG_HEAD;
	pages[i].order = order;
	pages[i].refs = 1;
	pages[i].prev = (uint32_t)(uintptr_t)ra;
	nfree -= 1U << order;
	spin_unlock(&pglock);

	paddr_t pa = pbase + ptoa(i);
	if (flags & UVM_ZERO)
		memset((void *)PHYS_TO_DMAP(pa), 0, PAGE_SIZE << order);
	return pa;
}

paddr_t
uvm_pages_alloc(int order, int flags)
{
	return pages_alloc(order, flags, __builtin_return_address(0));
}

/* Who holds how many pages: up to max callers (kmemstat -s).  Without the
 * lock, so roughly right while others allocate. */
int
uvm_page_sites(struct page_site *s, int max)
{
	uintptr_t base = (uintptr_t)uvm_page_sites & ~(uintptr_t)0xffffffff;
	int n = 0, k;

	for (uint32_t i = 0; i < npages; i++) {
		uint16_t fl = __atomic_load_n(&pages[i].flags, __ATOMIC_RELAXED);
		uint32_t cnt = 1U << pages[i].order;

		if (!(fl & (PG_HEAD | PG_FREE)))
			continue;
		if (fl & PG_FREE) {
			i += cnt - 1;
			continue;
		}
		for (k = 0; k < n && (uint32_t)s[k].ps_ra != pages[i].prev; k++)
			;
		if (k == n) {
			if (n == max)
				continue;
			s[n].ps_ra = base | pages[i].prev;
			s[n++].ps_pages = 0;
		}
		s[k].ps_pages += cnt;
		i += cnt - 1;
	}
	return n;
}

paddr_t
uvm_page_alloc_pa(int flags)
{
	paddr_t pa;

	/*
	 * Kernel allocations may dip into the pagedaemon's reserve, so this
	 * is the plain allocator plus a wait for frees (exit, munmap, the
	 * pagedaemon) before giving up.  Before the allocator is ready
	 * (boot) it panics on the spot, as before.
	 */
	for (int t = 0; t < 100; t++) {
		if ((pa = pages_alloc(0, flags, __builtin_return_address(0))) != 0)
			return pa;
		if (!ready)
			break;
		tsleep(&uvm_freewait, 0, "pwait", hz / 10);
	}
	panic("out of physical memory");
}

void
uvm_pages_free(paddr_t pa, int order)
{
	uint32_t i = (uint32_t)atop(pa - pbase);

	KASSERT(pa >= pbase && i < npages);
	spin_lock(&pglock);
	KASSERT(!(pages[i].flags & PG_FREE));
	pages[i].refs = 0;
	nfree += 1U << order;
	free_block(i, order);
	spin_unlock(&pglock);
}

/*
 * Give the allocator a frame it never managed (a reserved part of the
 * kernel image, such as the boot ramdisk once root is up).
 */
void
uvm_page_donate(paddr_t pa)
{
	uint32_t i = (uint32_t)atop(pa - pbase);

	KASSERT(pa >= pbase && i < npages);
	spin_lock(&pglock);
	pages[i].flags = 0;
	pages[i].refs = 0;
	nfree++;
	ntotal++;
	free_block(i, 0);
	spin_unlock(&pglock);
}

/*
 * Turn a 2^order block from uvm_pages_alloc into independent pages, each
 * with its own reference and freed on its own (the buddy merges them).
 */
void
uvm_pages_split(paddr_t pa, int order)
{
	uint32_t i = (uint32_t)atop(pa - pbase);

	spin_lock(&pglock);
	for (uint32_t k = 0; k < (1U << order); k++) {
		pages[i + k].flags = PG_HEAD;
		pages[i + k].order = 0;
		pages[i + k].refs = 1;
		pages[i + k].prev = pages[i].prev;
	}
	spin_unlock(&pglock);
}

void
uvm_page_free_pa(paddr_t pa)
{
	uvm_pages_free(pa, 0);
}

void
uvm_page_ref(paddr_t pa)
{
	struct vm_page *pg = PHYS_TO_VM_PAGE(pa);
	if (pg)
		__atomic_add_fetch(&pg->refs, 1, __ATOMIC_RELAXED);
}

int
uvm_page_unref(paddr_t pa)
{
	struct vm_page *pg = PHYS_TO_VM_PAGE(pa);
	int r;

	if (pg == NULL)
		return 1;
	r = (int)__atomic_sub_fetch(&pg->refs, 1, __ATOMIC_ACQ_REL);
	if (r == 0)
		uvm_page_free_pa(trunc_page(pa));
	return r;
}

/* One reference less on each page of a block that was split (it may still
 * be in one piece: then it goes back as that). */
void
uvm_pages_unref(paddr_t pa, int order)
{
	struct vm_page *pg = PHYS_TO_VM_PAGE(pa);
	int n = 1 << order, i;

	for (i = 0; i < n; i++)
		if (__atomic_load_n(&pg[i].refs, __ATOMIC_ACQUIRE) != 1)
			break;
	if (i == n) {
		for (i = 0; i < n; i++) {
			pg[i].refs = 0;
			pg[i].flags = 0;
		}
		uvm_pages_free(pa, order);
		return;
	}
	for (i = 0; i < n; i++)
		uvm_page_unref(pa + ((paddr_t)i << PAGE_SHIFT));
}

void
uvm_page_stats(size_t *total, size_t *free)
{
	*total = ntotal;
	*free = nfree;
}

size_t
uvm_page_nfree(void)
{
	return nfree;
}

/*
 * Allocate a page, waiting for the pagedaemon to make room when swap
 * is on.  Without swap this is the plain allocator (0 = out of memory).
 *
 * With swap, waits as long as memory keeps coming back (pages going
 * out to swap, or frees from exits and munmaps) and gives up only after
 * ~10 s without any: swap full or the disk gone.  A fixed limit made
 * user faults fail (SIGSEGV) whenever swap I/O was merely slow.
 */
void buf_bcstats(int64_t *, int64_t *, int64_t *);
void uvm_swap_counts(int *, int *);

paddr_t
uvm_page_alloc_wait(int flags)
{
	extern int pagedaemon_chan, uvm_freewait;
	extern size_t swap_lowat;
	extern uint64_t swap_pageouts, swap_drops;
	uint64_t outs = swap_pageouts + swap_drops;
	size_t lastfree = nfree;
	paddr_t pa;

	for (int idle = 0; idle < 100; idle++) {
		/*
		 * The pagedaemon frees memory with or without swap: it drops
		 * clean file pages, and pages anonymous ones out to swap.
		 */
		if (nfree < swap_lowat)
			wakeup(&pagedaemon_chan);
		/* keep a reserve for the kernel's own mallocs (swap I/O) */
		if (nfree > swap_lowat / 4 &&
		    (pa = uvm_pages_alloc(0, flags)) != 0)
			return pa;
		tsleep(&uvm_freewait, 0, "pgwait", hz / 10);
		if (swap_pageouts + swap_drops != outs || nfree > lastfree) {
			outs = swap_pageouts + swap_drops;
			idle = 0;
		}
		lastfree = nfree;
	}
	{
		int64_t nb, bpg, dirty;
		int stotal, sused;
		buf_bcstats(&nb, &bpg, &dirty);
		uvm_swap_counts(&stotal, &sused);
		printf("uvm: no page after 10 s idle: free %zu lowat %zu, "
		    "bufcache %lld pages (%lld dirty bufs), swap out %llu "
		    "drops %llu, slots %d/%d\n", (size_t)nfree, swap_lowat,
		    (long long)bpg, (long long)dirty,
		    (unsigned long long)swap_pageouts,
		    (unsigned long long)swap_drops, sused, stotal);
	}
	return 0;
}
