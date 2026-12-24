#ifndef _UVM_PAGE_H_
#define _UVM_PAGE_H_
#include <sys/param.h>

struct bootinfo;

#define UVM_ZERO	0x1

struct vm_page {
	uint32_t	next, prev;	/* buddy free list (page indices);
					   prev of a block in use: its caller */
	uint32_t	refs;		/* mappings sharing this frame (COW) */
	uint16_t	order;
	uint16_t	flags;
};
#define PG_FREE		0x1
#define PG_HEAD		0x2

void	uvm_page_init(struct bootinfo *);
int	uvm_page_ready(void);
paddr_t	uvm_page_alloc_pa(int flags);
paddr_t	uvm_pages_alloc(int order, int flags);	/* 2^order contiguous */
void	uvm_page_free_pa(paddr_t);
void	uvm_pages_split(paddr_t, int order);	/* block -> single pages */
void	uvm_pages_free(paddr_t, int order);
struct vm_page *PHYS_TO_VM_PAGE(paddr_t);
void	uvm_page_ref(paddr_t);
int	uvm_page_unref(paddr_t);	/* frees on last ref, returns new count */
void	uvm_pages_unref(paddr_t, int order);	/* a block split into pages */
void	uvm_page_stats(size_t *total, size_t *free);
size_t	uvm_page_nfree(void);
struct page_site {
	uintptr_t	ps_ra;		/* who called uvm_pages_alloc() */
	size_t		ps_pages;
};
int	uvm_page_sites(struct page_site *, int max);
paddr_t	uvm_page_alloc_wait(int flags);	/* sleeps for the pagedaemon; 0 = none */
void	uvm_page_donate(paddr_t);	/* add an unmanaged frame to the pool */
void	uvm_reserve(paddr_t, size_t);	/* before init: keep out of pool */
#endif
