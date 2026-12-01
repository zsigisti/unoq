#ifndef _UVM_EXTERN_H_
#define _UVM_EXTERN_H_
#include <sys/param.h>
#include <sys/queue.h>
#include <machine/pmap.h>
#include <uvm/uvm_page.h>
#include <uvm/uvm_swap.h>

struct vnode;
struct proc;

#define VM_MIN_ADDRESS		0x0000000000010000UL
#define VM_MAXUSER_ADDRESS	0x0000008000000000UL	/* 512 GiB */
#define USRSTACK		0x0000007ffff00000UL
#define MAXSSIZ			(8UL << 20)
#define SIGCODE_VA		(USRSTACK + 0x10000)	/* above the stack */
#define MMAP_BASE		0x0000004000000000UL

struct vm_map_entry {
	TAILQ_ENTRY(vm_map_entry) e_list;
	vaddr_t		 e_start, e_end;
	int		 e_prot, e_maxprot;
	int		 e_flags;
	struct vnode	*e_vp;		/* file backing (private copy) */
	off_t		 e_off;		/* file offset of e_start */
	off_t		 e_filesz;	/* bytes of file, rest zero */
};
#define ME_SHARED	0x01		/* MAP_SHARED anon: frames shared on fork */
#define ME_STACK	0x02
#define ME_IMMUTABLE	0x04
#define ME_SIGCODE	0x08		/* global page, never freed */
#define ME_GUARD	0x10

struct vmspace {
	int		 vm_refs;
	pmap_t		 vm_pmap;
	TAILQ_HEAD(, vm_map_entry) vm_entries;
	vaddr_t		 vm_daddr;	/* data segment start (brk) */
	vaddr_t		 vm_dend;	/* current break */
	vaddr_t		 vm_taddr;
	size_t		 vm_rss;
	u_int		 vm_gen;	/* bumped by map changes */
	void		*vm_shm;	/* wave1-ipc: SysV shm attachments */
};

struct vmspace	*uvmspace_alloc(void);
struct vmspace	*uvmspace_fork(struct vmspace *);
void		 uvmspace_free(struct vmspace *);
int		 uvm_map(struct vmspace *, vaddr_t *va, size_t len, int prot,
		    int flags, struct vnode *, off_t off, off_t filesz,
		    int fixed);
int		 uvm_unmap(struct vmspace *, vaddr_t, vaddr_t);
int		 uvm_range_free(struct vmspace *, vaddr_t, vaddr_t);
int		 uvm_protect(struct vmspace *, vaddr_t, vaddr_t, int prot);
int		 uvm_fault(struct vmspace *, vaddr_t, int write, int exec);
struct vm_map_entry *uvm_lookup(struct vmspace *, vaddr_t);
void		 uvm_init(void);
vaddr_t		 uvm_sigcode_map(struct vmspace *);

int	copyin(const void *uaddr, void *kaddr, size_t len);
int	copyout(const void *kaddr, void *uaddr, size_t len);
int	copyinstr(const void *uaddr, void *kaddr, size_t len, size_t *done);
int	copyoutstr(const void *kaddr, void *uaddr, size_t len, size_t *done);
int	kcopy(const void *src, void *dst, size_t len);

vaddr_t	kstack_alloc(void);
void	kstack_free(vaddr_t);
#endif
