/* pool(9) shim: see sys/pool.h. */
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/pool.h>
#include <sys/limits.h>
#include <uvm/uvm_page.h>
#include <machine/bootinfo.h>

static TAILQ_HEAD(, pool) pool_head = TAILQ_HEAD_INITIALIZER(pool_head);
static struct mutex pool_list_mtx = MUTEX_INITIALIZER(IPL_NONE);

static int
size_order(size_t n)
{
	int o = 0;

	while ((PAGE_SIZE << o) < n)
		o++;
	return o;
}

/* default slab allocator: pr_pgsize bytes of contiguous pages */
static void *
pool_page_alloc(struct pool *pp, int flags, int *slowdown)
{
	paddr_t pa;

	(void)flags;
	*slowdown = 0;
	pa = uvm_pages_alloc(size_order(pp->pr_pgsize), 0);
	if (pa == 0)
		return NULL;
	return (void *)(pa + DMAP_BASE);
}

static void
pool_page_free(struct pool *pp, void *v)
{
	uvm_pages_free((paddr_t)v - DMAP_BASE, size_order(pp->pr_pgsize));
}

struct pool_allocator pool_allocator_single = {
	pool_page_alloc, pool_page_free, PAGE_SIZE
};
struct pool_allocator pool_allocator_multi = {
	pool_page_alloc, pool_page_free, 0	/* any power of two */
};

void
pool_init(struct pool *pp, size_t size, u_int align, int ipl, int flags,
    const char *wchan, struct pool_allocator *palloc)
{
	size_t stride, pg;

	(void)ipl; (void)flags;
	memset(pp, 0, sizeof(*pp));
	mtx_init(&pp->pr_mtx, IPL_NONE);
	if (align == 0)
		align = 8;
	if (size >= 64 && align < 64)
		align = 64;	/* whole cache lines: safe for DMA cache ops */
	stride = roundup(size < sizeof(void *) ? sizeof(void *) : size, align);
	/* a slab holds at least 4 objects (a page for small ones) */
	pg = PAGE_SIZE;
	while (pg < stride * 4)
		pg <<= 1;
	if (palloc == &pool_allocator_single && pg > PAGE_SIZE)
		palloc = &pool_allocator_multi;
	pp->pr_wchan = wchan;
	pp->pr_size = size;
	pp->pr_stride = stride;
	pp->pr_align = align;
	pp->pr_pgsize = pg;
	pp->pr_alloc = palloc ? palloc : &pool_allocator_multi;
	pp->pr_hardlimit = UINT_MAX;
	mtx_enter(&pool_list_mtx);
	TAILQ_INSERT_TAIL(&pool_head, pp, pr_list);
	mtx_leave(&pool_list_mtx);
}

void pool_cache_init(struct pool *pp) { (void)pp; }
void pool_setlowat(struct pool *pp, int n) { (void)pp; (void)n; }
void pool_sethiwat(struct pool *pp, int n) { (void)pp; (void)n; }
void pool_set_constraints(struct pool *pp, const struct kmem_pa_mode *m)
{
	(void)pp; (void)m;	/* every slab is physically contiguous */
}
int pool_prime(struct pool *pp, int n) { (void)pp; (void)n; return 0; }

int
pool_sethardlimit(struct pool *pp, u_int n)
{
	mtx_enter(&pp->pr_mtx);
	pp->pr_hardlimit = n;
	mtx_leave(&pp->pr_mtx);
	return 0;
}

void
pool_destroy(struct pool *pp)
{
	mtx_enter(&pool_list_mtx);
	TAILQ_REMOVE(&pool_head, pp, pr_list);
	mtx_leave(&pool_list_mtx);
	/* slabs are leaked: nothing in unoq destroys a pool yet */
}

/* new slab into the free list; called without pr_mtx */
static int
pool_grow(struct pool *pp, int flags)
{
	int slowdown;
	char *v = pp->pr_alloc->pa_alloc(pp, flags, &slowdown);
	size_t n;

	if (v == NULL)
		return 0;
	n = pp->pr_pgsize / pp->pr_stride;
	mtx_enter(&pp->pr_mtx);
	for (size_t i = 0; i < n; i++) {
		void **o = (void **)(v + i * pp->pr_stride);
		*o = pp->pr_free;
		pp->pr_free = o;
	}
	pp->pr_nitems += n;
	pp->pr_npages++;
	mtx_leave(&pp->pr_mtx);
	return 1;
}

void *
pool_get(struct pool *pp, int flags)
{
	void **o;

	KASSERT((flags & (PR_WAITOK | PR_NOWAIT)) != 0);
	mtx_enter(&pp->pr_mtx);
	for (;;) {
		if (pp->pr_nout >= pp->pr_hardlimit) {
			if ((flags & (PR_NOWAIT | PR_LIMITFAIL)) != 0)
				goto fail;
		} else if ((o = pp->pr_free) != NULL) {
			pp->pr_free = *o;
			pp->pr_nitems--;
			pp->pr_nout++;
			pp->pr_nget++;
			mtx_leave(&pp->pr_mtx);
			if (flags & PR_ZERO)
				memset(o, 0, pp->pr_size);
			return o;
		} else {
			mtx_leave(&pp->pr_mtx);
			if (pool_grow(pp, flags)) {
				mtx_enter(&pp->pr_mtx);
				continue;
			}
			mtx_enter(&pp->pr_mtx);
			if (flags & PR_NOWAIT)
				goto fail;
		}
		/* PR_WAITOK: wait for a pool_put, or retry for memory */
		pp->pr_waiters++;
		msleep(pp, &pp->pr_mtx, PSWP, pp->pr_wchan ? pp->pr_wchan :
		    "pool", hz / 10);
		pp->pr_waiters--;
	}
fail:
	pp->pr_nfail++;
	mtx_leave(&pp->pr_mtx);
	return NULL;
}

void
pool_put(struct pool *pp, void *v)
{
	void **o = v;

	KASSERT(v != NULL);
	mtx_enter(&pp->pr_mtx);
	KASSERT(pp->pr_nout > 0);
	*o = pp->pr_free;
	pp->pr_free = o;
	pp->pr_nitems++;
	pp->pr_nout--;
	pp->pr_nput++;
	if (pp->pr_waiters)
		wakeup(pp);
	mtx_leave(&pp->pr_mtx);
}

void
pool_wakeup(struct pool *pp)
{
	wakeup(pp);
}

void
pool_stats(void (*fn)(const struct pool *))
{
	struct pool *pp;

	mtx_enter(&pool_list_mtx);
	TAILQ_FOREACH(pp, &pool_head, pr_list)
		fn(pp);
	mtx_leave(&pool_list_mtx);
}
