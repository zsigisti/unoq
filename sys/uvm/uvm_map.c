/*
 * Address spaces.  A vmspace is a sorted list of map entries over a
 * pmap.  Pages appear on first touch: anonymous memory is zero-filled,
 * file-backed private mappings are copied from the vnode (bytes past
 * e_filesz read as zero, which gives ELF .bss for free).  fork() shares
 * every resident private page read-only and marks it COW.
 */
#include <sys/systm.h>
#include <sys/malloc.h>
#include <sys/proc.h>
#include <sys/vnode.h>
#include <sys/mman.h>
#include <sys/uio.h>
#include <machine/cpu.h>
#include <machine/frame.h>
#include <machine/cpufunc.h>
#include <uvm/uvm_extern.h>
#include <sys/shm.h>		/* wave1-ipc: shmfork, shmexit */

static paddr_t	sigcode_pa;
extern char	sigcode[], esigcode[];

static struct vm_map_entry *
entry_alloc(void)
{
	return malloc(sizeof(struct vm_map_entry), M_DEVBUF, M_WAITOK | M_ZERO);
}

static void
entry_free(struct vm_map_entry *e)
{
	if (e->e_vp)
		vrele(e->e_vp);
	free(e, M_DEVBUF, sizeof(*e));
}

void
uvm_init(void)
{
	sigcode_pa = uvm_page_alloc_pa(UVM_ZERO);
	memcpy((void *)PHYS_TO_DMAP(sigcode_pa), sigcode, esigcode - sigcode);
	dcache_wb_poc(PHYS_TO_DMAP(sigcode_pa), PAGE_SIZE);
	icache_sync();
}

struct vmspace *
uvmspace_alloc(void)
{
	struct vmspace *vm = malloc(sizeof(*vm), M_DEVBUF, M_WAITOK | M_ZERO);

	vm->vm_refs = 1;
	vm->vm_pmap = pmap_create();
	TAILQ_INIT(&vm->vm_entries);
	return vm;
}

struct vm_map_entry *
uvm_lookup(struct vmspace *vm, vaddr_t va)
{
	struct vm_map_entry *e;

	TAILQ_FOREACH(e, &vm->vm_entries, e_list) {
		if (va < e->e_start)
			return NULL;
		if (va < e->e_end)
			return e;
	}
	return NULL;
}

/*
 * Frames taken out of a pmap wait here until the TLB no longer holds
 * them; only then are they unreferenced (and possibly reused).  One
 * ASID flush covers a big batch; a few pages get a flush each.
 */
#define REL_BATCH	64
#define REL_FLUSH_VA	8	/* up to this many: per-page TLB flushes */

struct relbatch {
	int	n;
	int	sigcode;		/* the shared sigcode page: never unref */
	paddr_t	pa[REL_BATCH];
	vaddr_t	va[REL_BATCH];
};

static void
rel_flush(pmap_t pm, struct relbatch *b)
{
	if (b->n == 0)
		return;
	dsb_ish();
	if (b->n > REL_FLUSH_VA)
		pmap_tlb_flush_asid(pm);
	else
		for (int i = 0; i < b->n; i++)
			pmap_tlb_flush_va(pm, b->va[i]);
	if (!b->sigcode)
		for (int i = 0; i < b->n; i++)
			uvm_page_unref(b->pa[i]);
	b->n = 0;
}

/*
 * Drop the frames of [s, e) from the pmap, an L3 table at a time.  Swap
 * slots are released, resident frames unreferenced after the TLB flush.
 */
static void
release_range(struct vmspace *vm, struct vm_map_entry *ent, vaddr_t s,
    vaddr_t e)
{
	pmap_t pm = vm->vm_pmap;
	struct relbatch b;

	b.n = 0;
	b.sigcode = (ent->e_flags & ME_SIGCODE) != 0;
	for (vaddr_t va = s; va < e;) {
		vaddr_t next = (va | L2_OFFSET) + 1;
		uint64_t *t;

		if (next > e || next == 0)
			next = e;
		if ((t = pmap_l3_table(pm, va, 0)) == NULL) {
			va = next;
			continue;
		}
		for (; va < next; va += PAGE_SIZE) {
			uint64_t *p = &t[(va >> L3_SHIFT) & Ln_ADDR_MASK];
			uint64_t v = *p;

			if (v == 0)
				continue;
			if (IS_SWP(v)) {
				uvm_swap_free(SWP_SLOT(v));
				*p = 0;
				continue;
			}
			if ((v & ATTR_DESCR_MASK) != L3_PAGE)
				continue;
			*p = 0;
			pm->pm_resident--;
			b.pa[b.n] = v & ATTR_ADDR_MASK;
			b.va[b.n++] = va;
			if (b.n == REL_BATCH)
				rel_flush(pm, &b);
		}
	}
	rel_flush(pm, &b);
}

/* Split so that an entry boundary exists at va. */
static void
clip(struct vmspace *vm, vaddr_t va)
{
	struct vm_map_entry *e = uvm_lookup(vm, va), *n;

	if (e == NULL || e->e_start == va)
		return;
	n = entry_alloc();
	*n = *e;
	n->e_start = va;
	if (n->e_vp) {
		vref(n->e_vp);
		off_t adv = va - e->e_start;
		n->e_off += adv;
		n->e_filesz = n->e_filesz > adv ? n->e_filesz - adv : 0;
	}
	e->e_end = va;
	if (e->e_vp && e->e_filesz > (off_t)(va - e->e_start))
		e->e_filesz = va - e->e_start;
	TAILQ_INSERT_AFTER(&vm->vm_entries, e, n, e_list);
}

int
uvm_unmap(struct vmspace *vm, vaddr_t s, vaddr_t e)
{
	struct vm_map_entry *ent, *next;

	s = trunc_page(s);
	e = round_page(e);
	for (ent = TAILQ_FIRST(&vm->vm_entries); ent; ent = ent->e_list.tqe_next)
		if (ent->e_end > s && ent->e_start < e &&
		    (ent->e_flags & ME_IMMUTABLE))
			return EPERM;
	vm->vm_gen++;
	clip(vm, s);
	clip(vm, e);
	for (ent = TAILQ_FIRST(&vm->vm_entries); ent; ent = next) {
		next = TAILQ_NEXT(ent, e_list);
		if (ent->e_start >= e)
			break;
		if (ent->e_end <= s)
			continue;
		release_range(vm, ent, ent->e_start, ent->e_end);
		TAILQ_REMOVE(&vm->vm_entries, ent, e_list);
		entry_free(ent);
	}
	return 0;
}

int
uvm_range_free(struct vmspace *vm, vaddr_t s, vaddr_t e)
{
	struct vm_map_entry *ent;

	TAILQ_FOREACH(ent, &vm->vm_entries, e_list)
		if (ent->e_end > s && ent->e_start < e)
			return 0;
	return 1;
}

static vaddr_t
find_space(struct vmspace *vm, vaddr_t hint, size_t len)
{
	struct vm_map_entry *ent;
	vaddr_t va = hint ? round_page(hint) : MMAP_BASE;

	if (va < VM_MIN_ADDRESS)
		va = VM_MIN_ADDRESS;
	TAILQ_FOREACH(ent, &vm->vm_entries, e_list) {
		if (ent->e_end <= va)
			continue;
		if (ent->e_start >= va + len)
			break;
		va = ent->e_end;
	}
	/* subtraction form: va + len may wrap for a huge hint */
	if (len > USRSTACK - MAXSSIZ || va > USRSTACK - MAXSSIZ - len)
		return 0;
	return va;
}

int
uvm_map(struct vmspace *vm, vaddr_t *vap, size_t len, int prot, int flags,
    struct vnode *vp, off_t off, off_t filesz, int fixed)
{
	struct vm_map_entry *n, *ent;
	vaddr_t va;
	int err;

	len = round_page(len);
	if (len == 0)
		return EINVAL;
	if (fixed) {
		va = *vap;
		if ((va & PAGE_MASK) || va < VM_MIN_ADDRESS ||
		    va + len > VM_MAXUSER_ADDRESS || va + len < va)
			return EINVAL;
		if (!uvm_range_free(vm, va, va + len) &&
		    (err = uvm_unmap(vm, va, va + len)) != 0)
			return err;
	} else {
		va = find_space(vm, *vap, len);
		if (va == 0)
			return ENOMEM;
	}
	n = entry_alloc();
	n->e_start = va;
	n->e_end = va + len;
	n->e_prot = prot;
	n->e_maxprot = PROT_READ | PROT_WRITE | PROT_EXEC;
	n->e_flags = flags;
	n->e_vp = vp;
	if (vp)
		vref(vp);
	n->e_off = off;
	n->e_filesz = filesz;
	TAILQ_FOREACH(ent, &vm->vm_entries, e_list)
		if (ent->e_start >= n->e_end)
			break;
	if (ent)
		TAILQ_INSERT_BEFORE(ent, n, e_list);
	else
		TAILQ_INSERT_TAIL(&vm->vm_entries, n, e_list);
	*vap = va;
	return 0;
}

int
uvm_protect(struct vmspace *vm, vaddr_t s, vaddr_t e, int prot)
{
	struct vm_map_entry *ent;

	s = trunc_page(s);
	e = round_page(e);
	/* check before clipping: a failure must not half-apply */
	TAILQ_FOREACH(ent, &vm->vm_entries, e_list)
		if (ent->e_end > s && ent->e_start < e &&
		    (ent->e_flags & ME_IMMUTABLE))
			return EPERM;
	vm->vm_gen++;
	clip(vm, s);
	clip(vm, e);
	TAILQ_FOREACH(ent, &vm->vm_entries, e_list) {
		if (ent->e_start >= e)
			break;
		if (ent->e_end <= s)
			continue;
		ent->e_prot = prot;
		/* re-enter resident pages with the new protection */
		for (vaddr_t va = ent->e_start; va < ent->e_end;
		    va += PAGE_SIZE) {
			uint64_t *pte = pmap_pte(vm->vm_pmap, va);
			if (pte == NULL || !(*pte & 1))
				continue;
			paddr_t pa = *pte & ATTR_ADDR_MASK;
			int cow = (*pte & ATTR_SW_COW) != 0;
			/*
			 * Keep the COW mark however prot changes: dropping it
			 * for a read-only prot would let a later write-protect
			 * expose the still-shared page as writable.
			 */
			pmap_enter(vm->vm_pmap, va, pa, prot,
			    cow ? PMAP_COW : 0);
		}
	}
	return 0;
}

vaddr_t
uvm_sigcode_map(struct vmspace *vm)
{
	vaddr_t va = SIGCODE_VA;

	uvm_map(vm, &va, PAGE_SIZE, PROT_READ | PROT_EXEC,
	    ME_SIGCODE | ME_IMMUTABLE, NULL, 0, 0, 1);
	uvm_page_ref(sigcode_pa);
	pmap_enter(vm->vm_pmap, va, sigcode_pa, PROT_READ | PROT_EXEC, 0);
	return va;
}

int
uvm_fault(struct vmspace *vm, vaddr_t va, int write, int exec)
{
	struct vm_map_entry *e;
	uint64_t *pte;
	paddr_t pa, npa;

	va = trunc_page(va);
	e = uvm_lookup(vm, va);
	if (e == NULL || (e->e_flags & ME_GUARD))
		return EFAULT;
	if ((write && !(e->e_prot & PROT_WRITE)) ||
	    (exec && !(e->e_prot & PROT_EXEC)) ||
	    (!write && !exec && !(e->e_prot & (PROT_READ | PROT_EXEC))))
		return EACCES;

	pte = pmap_pte_raw(vm->vm_pmap, va);
	if (pte && IS_SWP(*pte))
		return uvm_swap_in(vm, va, e, *pte);
	if (pte && (*pte & 1)) {
		/* the pagedaemon clears the Access Flag to see use */
		if (!(*pte & ATTR_AF)) {
			*pte |= ATTR_AF;
			dsb_ish();
			pmap_tlb_flush_va(vm->vm_pmap, va);
		}
		/* otherwise it must be a write to a COW page */
		if (!write || !(*pte & ATTR_SW_COW))
			return 0;	/* spurious (another CPU fixed it) */
		pa = *pte & ATTR_ADDR_MASK;
		struct vm_page *pg = PHYS_TO_VM_PAGE(pa);
		if (pg && pg->refs == 1) {
			pmap_enter(vm->vm_pmap, va, pa, e->e_prot, 0);
			return 0;
		}
		if ((npa = uvm_page_alloc_wait(0)) == 0)
			return ENOMEM;
		/* the wait may have slept: the page may have moved on */
		pte = pmap_pte(vm->vm_pmap, va);
		if (pte == NULL || (*pte & ATTR_ADDR_MASK) != pa ||
		    !(*pte & ATTR_SW_COW)) {
			uvm_page_free_pa(npa);
			return 0;
		}
		memcpy((void *)PHYS_TO_DMAP(npa), (void *)PHYS_TO_DMAP(pa),
		    PAGE_SIZE);
		pmap_enter(vm->vm_pmap, va, npa, e->e_prot, 0);
		uvm_page_unref(pa);
		return 0;
	}

	/*
	 * The waits below drop the giant lock: another thread may unmap or
	 * remap this range meanwhile, freeing e.  vm_gen is sampled before
	 * the first sleep and rechecked after it (and again after the file
	 * read), so a stale entry is never used.
	 */
	u_int gen = vm->vm_gen;
	if ((npa = uvm_page_alloc_wait(UVM_ZERO)) == 0)
		return ENOMEM;
	pte = pmap_pte_raw(vm->vm_pmap, va);
	if (vm->vm_gen != gen ||
	    (pte && ((*pte & 1) || IS_SWP(*pte)))) {	/* raced while we waited */
		uvm_page_free_pa(npa);
		return 0;
	}
	if (e->e_vp) {
		off_t rel = va - e->e_start;
		if (rel < e->e_filesz) {
			size_t n = MIN((off_t)PAGE_SIZE, e->e_filesz - rel);
			size_t resid;
			struct vnode *vp = e->e_vp;
			int err;

			vref(vp);
			err = vn_rdwr(UIO_READ, vp,
			    (void *)PHYS_TO_DMAP(npa), n, e->e_off + rel,
			    &resid);
			vrele(vp);
			if (err) {
				uvm_page_free_pa(npa);
				return err;
			}
			/*
			 * The read may have slept, and another thread of the
			 * process may have faulted the page in or changed the
			 * map meanwhile: let the access retry.
			 */
			pte = pmap_pte_raw(vm->vm_pmap, va);
			if (vm->vm_gen != gen ||
			    (pte && ((*pte & 1) || IS_SWP(*pte)))) {
				uvm_page_free_pa(npa);
				return 0;
			}
		}
	}
	pmap_enter(vm->vm_pmap, va, npa, e->e_prot, 0);
	vm->vm_rss++;
	return 0;
}

/*
 * fork: the child gets every page of a private entry.  Resident pages
 * are shared; writable ones become read-only + COW on both sides (the
 * parent's entries are rewritten in place).  Swapped-out pages share the
 * slot.  A table (512 pages) at a time, with one flush of the parent's
 * TLB per table that changed: per page this was two table walks and a
 * broadcast TLB invalidate (0.8 us a page, 79 ms for 384 MiB).
 */
static void
fork_private(pmap_t opm, pmap_t npm, struct vm_map_entry *e)
{
	int writable = (e->e_prot & PROT_WRITE) != 0;

	for (vaddr_t va = e->e_start; va < e->e_end;) {
		vaddr_t next = (va | L2_OFFSET) + 1;
		uint64_t *ot, *nt = NULL;
		int changed = 0;

		if (next > e->e_end || next == 0)
			next = e->e_end;
		if ((ot = pmap_l3_table(opm, va, 0)) == NULL) {
			va = next;
			continue;
		}
		for (; va < next; va += PAGE_SIZE) {
			unsigned i = (va >> L3_SHIFT) & Ln_ADDR_MASK;
			uint64_t v = ot[i];

			if (v == 0)
				continue;
			if (IS_SWP(v)) {
				/* the child shares the swap slot */
				uvm_swap_ref(SWP_SLOT(v));
			} else if ((v & ATTR_DESCR_MASK) == L3_PAGE) {
				uvm_page_ref(v & ATTR_ADDR_MASK);
				if (writable && (v & ATTR_AP_MASK) != ATTR_AP_URO) {
					v = (v & ~ATTR_AP_MASK) | ATTR_AP_URO |
					    ATTR_SW_COW;
					ot[i] = v;
					changed = 1;
				} else if (writable && !(v & ATTR_SW_COW)) {
					/* already read-only: only the mark */
					v |= ATTR_SW_COW;
					ot[i] = v;
				}
				npm->pm_resident++;
			} else
				continue;
			if (nt == NULL)
				nt = pmap_l3_table(npm, va, 1);
			nt[i] = v;
		}
		dsb_ish();
		if (changed)
			pmap_tlb_flush_asid(opm);
	}
}

struct vmspace *
uvmspace_fork(struct vmspace *old)
{
	struct vmspace *vm = uvmspace_alloc();
	struct vm_map_entry *e, *n;

	vm->vm_daddr = old->vm_daddr;
	vm->vm_dend = old->vm_dend;
	vm->vm_taddr = old->vm_taddr;
	TAILQ_FOREACH(e, &old->vm_entries, e_list) {
		n = entry_alloc();
		*n = *e;
		if (n->e_vp)
			vref(n->e_vp);
		TAILQ_INSERT_TAIL(&vm->vm_entries, n, e_list);
		if (e->e_flags & ME_SIGCODE) {
			uvm_page_ref(sigcode_pa);
			pmap_enter(vm->vm_pmap, n->e_start, sigcode_pa,
			    PROT_READ | PROT_EXEC, 0);
			continue;
		}
		if (e->e_flags & ME_SHARED) {
			/* populate fully so both sides share every frame */
			for (vaddr_t va = e->e_start; va < e->e_end;
			    va += PAGE_SIZE) {
				paddr_t pa;
				if (!pmap_extract(old->vm_pmap, va, &pa)) {
					uvm_fault(old, va, 0, 0);
					if (!pmap_extract(old->vm_pmap, va, &pa))
						continue;	/* fault failed: leave hole */
				}
				pa = trunc_page(pa);
				uvm_page_ref(pa);
				pmap_enter(vm->vm_pmap, va, pa, e->e_prot, 0);
			}
			continue;
		}
		fork_private(old->vm_pmap, vm->vm_pmap, e);
	}
	shmfork(old, vm);	/* wave1-ipc */
	return vm;
}

void
uvmspace_free(struct vmspace *vm)
{
	struct vm_map_entry *e;

	if (--vm->vm_refs > 0)
		return;
	shmexit(vm);		/* wave1-ipc */
	while ((e = TAILQ_FIRST(&vm->vm_entries)) != NULL) {
		release_range(vm, e, e->e_start, e->e_end);
		if (e->e_flags & ME_SIGCODE)
			uvm_page_unref(sigcode_pa);
		TAILQ_REMOVE(&vm->vm_entries, e, e_list);
		entry_free(e);
	}
	pmap_destroy(vm->vm_pmap);
	free(vm, M_DEVBUF, sizeof(*vm));
}

/*
 * Kernel-mode fault on a user address (copyin/copyout through
 * ldtr/sttr).  Returns 0 if resolved.
 */
int
uvm_fault_trap(struct trapframe *tf, int user)
{
	struct proc *p = curproc;
	uint32_t esr = (uint32_t)tf->tf_esr;
	uint32_t ec = (esr >> 26) & 0x3f;
	int write = (ec == 0x24 || ec == 0x25) && (esr & (1 << 6)) &&
	    !(esr & (1 << 8) /* cache maintenance */);
	int exec = (ec == 0x20 || ec == 0x21);
	vaddr_t far = tf->tf_far;
	int err;

	if (p == NULL || (p->p_flag & P_SYSTEM) || p->p_vmspace == NULL ||
	    far >= VM_MAXUSER_ADDRESS)
		goto bad;
	err = uvm_fault(p->p_vmspace, far, write, exec);
	if (err == 0)
		return 0;
bad:
	if (!user && p && p->p_onfault) {
		tf->tf_elr = p->p_onfault;
		p->p_onfault = 0;
		tf->tf_x[0] = EFAULT;
		return 0;
	}
	return -1;
}
