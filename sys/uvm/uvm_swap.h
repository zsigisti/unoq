#ifndef _UVM_SWAP_H_
#define _UVM_SWAP_H_
#include <sys/types.h>

struct vmspace;
struct vm_map_entry;

/*
 * A swapped-out page is an invalid PTE (bits 1:0 clear: the MMU ignores
 * the rest) with a software bit and the swap slot in the address field.
 */
#define SWP_MARK	(1ULL << 58)
#define SWP_SHIFT	12
#define SWP_SLOT(m)	((uint32_t)(((m) & 0x0000fffffffff000ULL) >> SWP_SHIFT))
#define IS_SWP(pte)	(((pte) & 1) == 0 && ((pte) & SWP_MARK))

void	uvm_swap_init(void);
int	uvm_swap_enabled(void);
void	uvm_swap_counts(int *, int *);
void	uvm_swap_free(uint32_t slot);
void	uvm_swap_ref(uint32_t slot);
int	uvm_swap_in(struct vmspace *, vaddr_t, struct vm_map_entry *, uint64_t);
#endif
