#ifndef _MACHINE_PMAP_H_
#define _MACHINE_PMAP_H_
#include <sys/param.h>
#include <machine/pte.h>
#include <machine/bootinfo.h>
#include <sys/lock.h>

struct pmap {
	paddr_t		pm_l1pa;	/* root table (TTBR0) */
	uint64_t	*pm_l1;		/* DMAP view */
	uint16_t	pm_asid;
	uint32_t	pm_asid_gen;
	int		pm_refs;
	size_t		pm_resident;
	/*
	 * PTE changes made under a shared address-space lock (concurrent
	 * faults of one process).  Exclusive holders of the address-space
	 * lock may skip it: nobody else is inside.  Never sleeps; build the
	 * tables first with pmap_prepare().
	 */
	struct spinlock	pm_lock;
};
typedef struct pmap *pmap_t;

#include <sys/mman.h>

/* a user PTE without write access; one without any stays as it is */
static inline uint64_t
pte_readonly(uint64_t v)
{
	return (v & ATTR_AP_MASK) == ATTR_AP_KRO ? v :
	    (v & ~ATTR_AP_MASK) | ATTR_AP_URO;
}

#define PMAP_CACHE_WB	0
#define PMAP_CACHE_DEV	1
#define PMAP_CACHE_NC	2

void	pmap_bootstrap(struct bootinfo *);
uint64_t *pmap_l3_table(pmap_t, vaddr_t, int);
void	pmap_prepare(pmap_t, vaddr_t);
int	pmap_is_shared(pmap_t, vaddr_t);
int	pmap_is_huge(pmap_t, vaddr_t);
int	pmap_enter_huge(pmap_t, vaddr_t, paddr_t, int prot);
int	pmap_share(pmap_t, pmap_t, vaddr_t);
int	pmap_unshare(pmap_t, vaddr_t, int wait);
void	pmap_drop_shared(pmap_t, vaddr_t);
void	pmap_drop_all_shared(pmap_t);
int	pmap_enter_new(pmap_t, vaddr_t, const paddr_t *, int n, int prot, int flags,
	    uint64_t *skipped);
paddr_t	pmap_steal_page(void);		/* before the page allocator */
vaddr_t	pmap_mapdev(paddr_t, size_t);
vaddr_t	pmap_mapdev_attr(paddr_t, size_t, int);
void	pmap_kenter(vaddr_t, paddr_t, int prot, int cache);
void	pmap_kremove(vaddr_t, size_t);
int	pmap_kextract(vaddr_t, paddr_t *);
void	pmap_protect_kernel(void);

pmap_t	pmap_create(void);
void	pmap_destroy(pmap_t);
int	pmap_enter(pmap_t, vaddr_t, paddr_t, int prot, int flags);
void	pmap_remove(pmap_t, vaddr_t, vaddr_t);
int	pmap_extract(pmap_t, vaddr_t, paddr_t *);
uint64_t *pmap_pte(pmap_t, vaddr_t);
uint64_t *pmap_pte_raw(pmap_t, vaddr_t);
void	pmap_set_swap(pmap_t, vaddr_t, uint64_t);
void	pmap_activate(pmap_t);
void	pmap_deactivate(void);
void	pmap_tlb_flush_va(pmap_t, vaddr_t);
void	pmap_tlb_flush_asid(pmap_t);
extern struct pmap kernel_pmap;

#define PMAP_WIRED	0x1
#define PMAP_COW	0x2
#define PMAP_FCLEAN	0x4	/* file page, unwritten: read-only until written */
#endif
