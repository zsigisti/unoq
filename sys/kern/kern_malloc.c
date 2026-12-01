/*
 * Kernel malloc: power-of-two buckets (32 B .. 2 KiB) carved from pages,
 * larger requests straight from the buddy allocator.  A 16-byte header
 * records the size class so free() does not need the caller's size.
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
	uint16_t	pad;
	uint64_t	size;
};

struct freeobj { struct freeobj *next; };

static struct freeobj	*bucket[MAXSHIFT + 1];
static struct spinlock	 mlock;
static size_t		 inuse;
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

void *
malloc(size_t size, int type, int flags)
{
	size_t need = size + HDR;
	struct hdr *h;
	(void)type;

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
				if (flags & M_NOWAIT)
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
				bucket[s] = f;
			}
		}
		h = (struct hdr *)bucket[s];
		bucket[s] = bucket[s]->next;
		inuse += 1U << s;
		spin_unlock(&mlock);
		h->shift = (uint16_t)s;
	} else {
		int o = order_for(need);
		paddr_t pa = kmem_pages(o, flags);
		if (pa == 0) {
			if (flags & M_NOWAIT)
				return NULL;
			panic("malloc: out of memory (%zu bytes)", size);
		}
		h = (struct hdr *)PHYS_TO_DMAP(pa);
		h->shift = (uint16_t)(0x100 + o);
	}
	h->magic = MAGIC;
	h->size = size;
	if (flags & M_ZERO)
		memset(h + 1, 0, size);
	return h + 1;
}

void *
mallocarray(size_t n, size_t sz, int type, int flags)
{
	if (sz && n > ((size_t)-1) / sz)
		panic("mallocarray overflow");
	return malloc(n * sz, type, flags);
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
		panic("free: bad pointer %p", p);
	h->magic = 0;
	if (h->shift >= 0x100) {
		uvm_pages_free(DMAP_TO_PHYS((vaddr_t)h), h->shift - 0x100);
		return;
	}
	spin_lock(&mlock);
	inuse -= 1U << h->shift;
	struct freeobj *f = (struct freeobj *)h;
	int s = h->shift;
	f->next = bucket[s];
	bucket[s] = f;
	spin_unlock(&mlock);
}

size_t
malloc_inuse(void)
{
	return inuse;
}
