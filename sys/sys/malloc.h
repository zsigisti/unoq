#ifndef _SYS_MALLOC_H_
#define _SYS_MALLOC_H_
#include <sys/types.h>
#define M_WAITOK	0x0001
#define M_NOWAIT	0x0002
#define M_CANFAIL	0x0004	/* with M_WAITOK: NULL, not a panic */
#define M_ZERO		0x0008
#define M_DEVBUF	2
#define M_TEMP		127
void	*malloc(size_t, int, int);
void	free(void *, int, size_t);
void	*mallocarray(size_t, size_t, int, int);
void	malloc_init(void);

/* accounting, see kern_malloc.c and kmemstat(8) */
struct malloc_site {
	uintptr_t	ms_ra;		/* call site (0: table overflow) */
	size_t		ms_count;	/* live allocations */
	size_t		ms_bytes;	/* live bytes, rounded to the class */
	size_t		ms_peak;	/* most live allocations at once */
	size_t		ms_calls;	/* allocations ever */
};
#define MALLOC_NBUCKETS	7		/* 32 B .. 2 KiB */
struct malloc_stats {
	size_t		mst_inuse;	/* bucket bytes handed out */
	size_t		mst_large_bytes, mst_large_count;
	unsigned	mst_nsites;
	struct {
		size_t	mb_size, mb_pages, mb_free;
	} mst_bucket[MALLOC_NBUCKETS];
};
void	malloc_stats(struct malloc_stats *);
int	malloc_sites(struct malloc_site *, int, int);
#endif
