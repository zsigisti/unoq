#ifndef _SYS_POOL_H_
#define _SYS_POOL_H_
/*
 * pool(9) on unoq: fixed-size object caches carved from slabs of
 * pr_pgsize bytes (physically contiguous, from the page allocator or the
 * pool's own pool_allocator).  Slabs are never returned; freed objects
 * go back on the pool's free list.  Safe from interrupt context with
 * PR_NOWAIT.
 */
#include <sys/types.h>
#include <sys/queue.h>
#include <sys/mutex.h>

struct pool;
struct kmem_pa_mode;

struct pool_allocator {
	void		*(*pa_alloc)(struct pool *, int, int *);
	void		 (*pa_free)(struct pool *, void *);
	size_t		   pa_pagesz;
};

struct pool {
	struct mutex	 pr_mtx;
	const char	*pr_wchan;
	size_t		 pr_size;	/* object size as asked for */
	size_t		 pr_stride;	/* object size in the slab */
	u_int		 pr_align;
	size_t		 pr_pgsize;	/* slab size */
	struct pool_allocator *pr_alloc;
	void		*pr_free;	/* free objects, linked in place */
	u_int		 pr_hardlimit;
	u_int		 pr_nout;	/* objects handed out */
	u_int		 pr_nitems;	/* objects free */
	u_long		 pr_nget, pr_nput, pr_nfail;
	u_int		 pr_npages;
	u_int		 pr_waiters;
	TAILQ_ENTRY(pool) pr_list;
};

#define PR_WAITOK	0x0001
#define PR_NOWAIT	0x0002
#define PR_LIMITFAIL	0x0004
#define PR_ZERO		0x0008
#define PR_RWLOCK	0x0010
#define PR_WANTED	0x0100

extern struct pool_allocator pool_allocator_single;
extern struct pool_allocator pool_allocator_multi;

void	pool_init(struct pool *, size_t, u_int, int, int, const char *,
	    struct pool_allocator *);
void	pool_cache_init(struct pool *);
void	pool_destroy(struct pool *);
void	pool_setlowat(struct pool *, int);
void	pool_sethiwat(struct pool *, int);
int	pool_sethardlimit(struct pool *, u_int);
void	pool_set_constraints(struct pool *, const struct kmem_pa_mode *);
void	*pool_get(struct pool *, int);
void	pool_put(struct pool *, void *);
void	pool_wakeup(struct pool *);
int	pool_prime(struct pool *, int);
void	pool_stats(void (*)(const struct pool *));
#endif
