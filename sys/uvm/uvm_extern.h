#ifndef _UVM_EXTERN_H_
#define _UVM_EXTERN_H_
#include <sys/param.h>
#include <sys/queue.h>
#include <sys/lock.h>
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
/*
 * struct ps_strings at the very top of the stack, as OpenBSD has it:
 * libc's setproctitle() writes it and pthread_stackseg_np() takes its
 * address (vm.psstrings) as the main thread's stack top.
 */
#define PS_STRINGS		(USRSTACK - 64)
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
#define ME_TEXT		0x20		/* file mapped executable: counted in v_textcount */

/*
 * The address-space lock: map entries, page tables (PTEs, pm_resident)
 * and vm_rss of one vmspace.  Sleepable and recursive per thread, so a
 * holder may allocate (and sleep) and uvm_map may call uvm_unmap.  It is
 * independent of the giant lock; the order is giant -> vmspace lock
 * (taking the giant lock while holding it is allowed too, because a
 * giant-lock holder never spins on it: it sleeps, which releases the
 * giant lock).  Page faults take only this lock, plus the giant lock for
 * file and swap I/O.
 */
struct vmlock {
	struct spinlock	 vl_spin;
	struct proc	*vl_owner;
	int		 vl_depth;
	int		 vl_waiters;
};

struct vmspace {
	struct vmlock	 vm_lock;
	int		 vm_refs;	/* atomic */
	pmap_t		 vm_pmap;
	TAILQ_HEAD(, vm_map_entry) vm_entries;
	vaddr_t		 vm_daddr;	/* data segment start (brk) */
	vaddr_t		 vm_dend;	/* current break */
	vaddr_t		 vm_taddr;
	size_t		 vm_rss;
	u_int		 vm_gen;	/* bumped by map changes */
	struct vm_map_entry *vm_hint;	/* last uvm_lookup hit; NULL after changes */
	void		*vm_shm;	/* wave1-ipc: SysV shm attachments */
};

void		 vm_lock(struct vmspace *);
int		 vm_trylock(struct vmspace *);
void		 vm_unlock(struct vmspace *);
int		 vm_lock_release_all(struct vmspace *);
void		 vm_lock_reacquire(struct vmspace *, int);
int		 vm_locked(struct vmspace *);
#define VM_ASSERT_LOCKED(vm)	KASSERT(vm_locked(vm))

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
paddr_t		 uvm_fault_page_alloc(struct vmspace *, int flags);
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
