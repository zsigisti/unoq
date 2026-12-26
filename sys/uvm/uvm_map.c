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
#include <sys/witness.h>
#include <sys/vnode.h>
#include <sys/mman.h>
#include <sys/uio.h>
#include <machine/cpu.h>
#include <machine/frame.h>
#include <machine/cpufunc.h>
#include <uvm/uvm_extern.h>
#include <sys/unoq_sysctl.h>
#include <sys/shm.h>		/* wave1-ipc: shmfork, shmexit */

static paddr_t	sigcode_pa;
static int	fault_around_on = 1;	/* boot option nofaultaround: off */

/* ---- the address-space lock (see uvm_extern.h) ---- */

static uint64_t
vl_unlock_spin(void *arg)
{
	struct spinlock *l = arg;
	uint64_t daif = l->saved_daif;

	l->owner = -1;
	__atomic_store_n(&l->locked, 0, __ATOMIC_RELEASE);
	return daif;
}

/* curproc's shared-hold record for l, or -1 */
static int
vl_rdslot(struct proc *p, struct vmspace *vm)
{
	if (p->p_vmrd[0] == vm)
		return 0;
	if (p->p_vmrd[1] == vm)
		return 1;
	return -1;
}

static void
vl_enter(struct vmspace *vm, int depth)
{
	struct vmlock *l = &vm->vm_lock;
	struct proc *p = curproc;

	if (vl_rdslot(p, vm) >= 0)
		panic("vm_lock: exclusive asked while holding it shared");
	spin_lock(&l->vl_spin);
	if (l->vl_owner == p) {
		l->vl_depth += depth;
		spin_unlock(&l->vl_spin);
		return;
	}
	while (l->vl_owner != NULL || l->vl_readers != 0) {
		l->vl_wwaiting++;
		sleep_interlocked(l, 0, "vmlock", 0, vl_unlock_spin,
		    &l->vl_spin);
		spin_lock(&l->vl_spin);
		l->vl_wwaiting--;
	}
	l->vl_owner = p;
	l->vl_depth = depth;
	spin_unlock(&l->vl_spin);
}

static void
vl_enter_shared(struct vmspace *vm, int depth)
{
	struct vmlock *l = &vm->vm_lock;
	struct proc *p = curproc;
	int i = vl_rdslot(p, vm);

	if (i >= 0) {			/* nested: never waits */
		p->p_vmrdn[i] += depth;
		return;
	}
	spin_lock(&l->vl_spin);
	if (l->vl_owner == p) {		/* exclusive owner: just nests */
		l->vl_depth += depth;
		spin_unlock(&l->vl_spin);
		return;
	}
	/* queued writers go first, so a stream of faults can't starve them */
	while (l->vl_owner != NULL || l->vl_wwaiting != 0) {
		l->vl_waiters++;
		sleep_interlocked(l, 0, "vmlockr", 0, vl_unlock_spin,
		    &l->vl_spin);
		spin_lock(&l->vl_spin);
		l->vl_waiters--;
	}
	l->vl_readers++;
	spin_unlock(&l->vl_spin);
	i = p->p_vmrd[0] == NULL ? 0 : 1;
	if (p->p_vmrd[i] != NULL)
		panic("vm_lock_shared: more than two address spaces");
	p->p_vmrd[i] = vm;
	p->p_vmrdn[i] = depth;
}

/* witness: every vmspace's lock is one class */
static char vm_lock_class;

void
vm_lock(struct vmspace *vm)
{
	vl_enter(vm, 1);
	WITNESS_ACQ(WIT_VMLOCK, &vm_lock_class, NULL, 0);
}

void
vm_lock_shared(struct vmspace *vm)
{
	vl_enter_shared(vm, 1);
	WITNESS_ACQ(WIT_VMLOCK, &vm_lock_class, NULL, 0);
}

int
vm_trylock(struct vmspace *vm)
{
	struct vmlock *l = &vm->vm_lock;
	int ok = 1;

	if (vl_rdslot(curproc, vm) >= 0)
		return 0;
	spin_lock(&l->vl_spin);
	if (l->vl_owner == curproc)
		l->vl_depth++;
	else if (l->vl_owner == NULL && l->vl_readers == 0) {
		l->vl_owner = curproc;
		l->vl_depth = 1;
	} else
		ok = 0;
	spin_unlock(&l->vl_spin);
	if (ok)
		WITNESS_ACQ(WIT_VMLOCK, &vm_lock_class, NULL, 1);
	return ok;
}

/* the last shared hold went: let a writer (or more readers) in */
static void
vl_drop_reader(struct vmlock *l)
{
	int wake;

	spin_lock(&l->vl_spin);
	KASSERT(l->vl_readers > 0);
	wake = --l->vl_readers == 0 && l->vl_wwaiting != 0;
	spin_unlock(&l->vl_spin);
	if (wake)
		wakeup(l);
}

void
vm_unlock(struct vmspace *vm)
{
	struct vmlock *l = &vm->vm_lock;
	struct proc *p = curproc;
	int i, wake = 0;

	WITNESS_REL(WIT_VMLOCK, &vm_lock_class);
	if ((i = vl_rdslot(p, vm)) >= 0) {
		if (--p->p_vmrdn[i] == 0) {
			p->p_vmrd[i] = NULL;
			vl_drop_reader(l);
		}
		return;
	}
	spin_lock(&l->vl_spin);
	KASSERT(l->vl_owner == p && l->vl_depth > 0);
	if (--l->vl_depth == 0) {
		l->vl_owner = NULL;
		wake = l->vl_waiters != 0 || l->vl_wwaiting != 0;
	}
	spin_unlock(&l->vl_spin);
	if (wake)
		wakeup(l);
}

/*
 * Drop it however deep it is held (around a long sleep).  Returns the
 * depth, negative for a shared hold; vm_lock_reacquire takes it back in
 * the same mode.
 */
int
vm_lock_release_all(struct vmspace *vm)
{
	struct vmlock *l = &vm->vm_lock;
	struct proc *p = curproc;
	int i, depth, wake;

	if ((i = vl_rdslot(p, vm)) >= 0) {
		depth = p->p_vmrdn[i];
		p->p_vmrd[i] = NULL;
		p->p_vmrdn[i] = 0;
		WITNESS_REL_ALL(WIT_VMLOCK, &vm_lock_class);
		vl_drop_reader(l);
		return -depth;
	}
	spin_lock(&l->vl_spin);
	if (l->vl_owner != p) {
		spin_unlock(&l->vl_spin);
		return 0;
	}
	depth = l->vl_depth;
	WITNESS_REL_ALL(WIT_VMLOCK, &vm_lock_class);
	l->vl_depth = 0;
	l->vl_owner = NULL;
	wake = l->vl_waiters != 0 || l->vl_wwaiting != 0;
	spin_unlock(&l->vl_spin);
	if (wake)
		wakeup(l);
	return depth;
}

void
vm_lock_reacquire(struct vmspace *vm, int depth)
{
	int n = depth < 0 ? -depth : depth;

	if (n == 0)
		return;
	if (depth < 0)
		vl_enter_shared(vm, n);
	else
		vl_enter(vm, n);
	for (int i = 0; i < n; i++)
		WITNESS_ACQ(WIT_VMLOCK, &vm_lock_class, NULL, i > 0);
}

/* held by curproc, in either mode */
int
vm_locked(struct vmspace *vm)
{
	return vm->vm_lock.vl_owner == curproc ||
	    vl_rdslot(curproc, vm) >= 0;
}

/* how deep curproc holds it (either mode), 0 if not */
int
vm_lock_depth(struct vmspace *vm)
{
	int i = vl_rdslot(curproc, vm);

	if (i >= 0)
		return curproc->p_vmrdn[i];
	return vm->vm_lock.vl_owner == curproc ? vm->vm_lock.vl_depth : 0;
}

extern char	sigcode[], esigcode[];

static struct vm_map_entry *
entry_alloc(void)
{
	return malloc(sizeof(struct vm_map_entry), M_DEVBUF, M_WAITOK | M_ZERO);
}

/*
 * Vnode references are atomic (v_usecount); the map code is under the
 * address-space lock.
 */
/*
 * An entry's vnode reference.  An executable file mapping (ME_TEXT) is
 * also counted in v_textcount: while any exists the file can't be
 * opened for writing or truncated (ETXTBSY), because the pagedaemon
 * drops clean pages of it and reads them back from the file.
 */
static void
e_vref(struct vm_map_entry *e)
{
	vref(e->e_vp);
	if (e->e_flags & ME_SHFILE)
		uvn_attach(e->e_vp);
	if (e->e_flags & ME_TEXT) {
		/* a copy of a text mapping: exec's check already passed */
		mtx_enter(&e->e_vp->v_mtx);
		e->e_vp->v_textcount++;
		mtx_leave(&e->e_vp->v_mtx);
	}
}

/*
 * Freed under the address-space lock: the vnode's last reference goes
 * to the vrele thread (its inactive takes the file system's lock, which
 * a write(2) holds while it faults: the other order).
 */
static void
entry_free(struct vm_map_entry *e)
{
	if (e->e_vp) {
		if (e->e_flags & ME_TEXT)
			vn_text_put(e->e_vp);
		if (e->e_flags & ME_SHFILE)
			uvn_detach(e->e_vp);
		vrele_deferred(e->e_vp);
	}
	free(e, M_DEVBUF, sizeof(*e));
}

void
uvm_init(void)
{
	if (cmdline_get("nofaultaround"))
		fault_around_on = 0;
	sigcode_pa = uvm_page_alloc_pa(UVM_ZERO);
	memcpy((void *)PHYS_TO_DMAP(sigcode_pa), sigcode, esigcode - sigcode);
	dcache_wb_poc(PHYS_TO_DMAP(sigcode_pa), PAGE_SIZE);
	icache_sync();
	tk_init((char *)PHYS_TO_DMAP(sigcode_pa) + SIGCODE_TK);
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

/*
 * Page-fault profile (kern.1003, struct faultprof): phase times summed
 * over all faults while on.  fp_on 2 also turns the lookup hint off, to
 * measure what it saves.
 */
struct faultprof faultprof;

static inline uint64_t
fp_now(void)
{
	return READ_SPECIALREG(cntvct_el0);
}
#define FP_ADD(f, v) \
	__atomic_add_fetch(&faultprof.f, (v), __ATOMIC_RELAXED)

/*
 * The entry holding va.  vm_hint is the entry the last lookup found: a
 * fault usually lands in the same mapping as the one before, and the
 * list walk is linear in the number of mappings (a dynamically linked
 * program has dozens).  The hint is only a pointer compared against
 * the list under the address-space lock; any map change clears it.
 */
struct vm_map_entry *
uvm_lookup(struct vmspace *vm, vaddr_t va)
{
	/* faults share the lock and all set the hint: one atomic word */
	struct vm_map_entry *e = __atomic_load_n(&vm->vm_hint, __ATOMIC_RELAXED);
	uint64_t walked = 0;

	if (e != NULL && faultprof.fp_on != 2 && va >= e->e_start &&
	    va < e->e_end)
		return e;
	TAILQ_FOREACH(e, &vm->vm_entries, e_list) {
		walked++;
		if (va < e->e_start)
			break;
		if (va < e->e_end) {
			__atomic_store_n(&vm->vm_hint, e, __ATOMIC_RELAXED);
			if (faultprof.fp_on)
				FP_ADD(fp_walked, walked);
			return e;
		}
	}
	if (faultprof.fp_on)
		FP_ADD(fp_walked, walked);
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
		if (pmap_is_shared(pm, va)) {
			if (next - va == L2_SIZE) {
				pmap_drop_shared(pm, va);
				va = next;
				continue;
			}
			pmap_unshare(pm, va, 1);
		}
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
		e_vref(n);
		off_t adv = va - e->e_start;
		n->e_off += adv;
		n->e_filesz = n->e_filesz > adv ? n->e_filesz - adv : 0;
	}
	e->e_end = va;
	if (e->e_vp && e->e_filesz > (off_t)(va - e->e_start))
		e->e_filesz = va - e->e_start;
	TAILQ_INSERT_AFTER(&vm->vm_entries, e, n, e_list);
}

static int
uvm_unmap_locked(struct vmspace *vm, vaddr_t s, vaddr_t e)
{
	struct vm_map_entry *ent, *next;

	s = trunc_page(s);
	e = round_page(e);
	for (ent = TAILQ_FIRST(&vm->vm_entries); ent; ent = ent->e_list.tqe_next)
		if (ent->e_end > s && ent->e_start < e &&
		    (ent->e_flags & ME_IMMUTABLE))
			return EPERM;
	vm->vm_gen++;
	vm->vm_hint = NULL;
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
	/*
	 * clip() looks entries up, which sets the hint again, to entries
	 * this loop may just have freed.  A dangling hint matched another
	 * process's entry once the memory was reused (same address layout),
	 * and the fault mapped with that entry's protection: a read-only
	 * page in a writable mapping, faulting forever (smpstress faults).
	 */
	vm->vm_hint = NULL;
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

static int
uvm_map_locked(struct vmspace *vm, vaddr_t *vap, size_t len, int prot, int flags,
    struct vnode *vp, off_t off, off_t filesz, int fixed)
{
	struct vm_map_entry *n, *ent;
	vaddr_t va;
	int err;

	const int nomerge = ME_SHARED | ME_STACK | ME_SIGCODE | ME_GUARD |
	    ME_IMMUTABLE;
	struct vm_map_entry *prev;

	len = round_page(len);
	if (len == 0)
		return EINVAL;
	if (fixed) {
		va = *vap;
		if ((va & PAGE_MASK) || va < VM_MIN_ADDRESS ||
		    va + len > VM_MAXUSER_ADDRESS || va + len < va)
			return EINVAL;
		if (!uvm_range_free(vm, va, va + len) &&
		    (err = uvm_unmap_locked(vm, va, va + len)) != 0)
			return err;
	} else {
		va = 0;
		/* big anonymous memory where huge_fault() can work */
		if (len >= L2_SIZE && vp == NULL && *vap == 0 &&
		    !(flags & nomerge) &&
		    (va = find_space(vm, 0, len + L2_SIZE)) != 0)
			va = (va + L2_OFFSET) & ~(vaddr_t)L2_OFFSET;
		/*
		 * Every other one starts a page later (find_space() left room
		 * for it).  Arrays used side by side would otherwise keep
		 * hitting the same DRAM bank, which address bit 12 helps to
		 * choose here: 10 % of STREAM add and triad.  Not for small
		 * ones, which would lose too much of their 2 MiB pages.
		 */
		if (va != 0 && len >= 8 * L2_SIZE && (vm->vm_nbig++ & 1))
			va += PAGE_SIZE;
		if (va == 0)
			va = find_space(vm, *vap, len);
		if (va == 0)
			return ENOMEM;
	}
	/*
	 * Anonymous memory next to more of the same is one mapping: heaps
	 * grow in small steps, and huge_fault() wants 2 MiB in one entry.
	 */
	if (vp == NULL && !(flags & nomerge)) {
		TAILQ_FOREACH(ent, &vm->vm_entries, e_list)
			if (ent->e_start >= va + len)
				break;
		prev = ent != NULL ? TAILQ_PREV(ent, entrylist, e_list) :
		    TAILQ_LAST(&vm->vm_entries, entrylist);
		if (prev != NULL && prev->e_end == va && prev->e_vp == NULL &&
		    prev->e_prot == prot && prev->e_flags == flags) {
			prev->e_end = va + len;
			*vap = va;
			return 0;
		}
		if (ent != NULL && ent->e_start == va + len &&
		    ent->e_vp == NULL && ent->e_prot == prot &&
		    ent->e_flags == flags) {
			ent->e_start = va;
			*vap = va;
			return 0;
		}
	}
	n = entry_alloc();
	n->e_start = va;
	n->e_end = va + len;
	n->e_prot = prot;
	n->e_maxprot = PROT_READ | PROT_WRITE | PROT_EXEC;
	n->e_flags = flags;
	n->e_vp = vp;
	/* code written through a second, shared mapping is not a program */
	if (vp && (prot & PROT_EXEC) && !(flags & ME_SHFILE))
		n->e_flags |= ME_TEXT;
	if (vp)
		e_vref(n);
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

static int
uvm_protect_locked(struct vmspace *vm, vaddr_t s, vaddr_t e, int prot)
{
	struct vm_map_entry *ent;

	s = trunc_page(s);
	e = round_page(e);
	/* check before clipping: a failure must not half-apply */
	TAILQ_FOREACH(ent, &vm->vm_entries, e_list)
		if (ent->e_end > s && ent->e_start < e &&
		    (ent->e_flags & ME_IMMUTABLE))
			return EPERM;
		else if (ent->e_end > s && ent->e_start < e &&
		    (prot & PROT_WRITE) && (ent->e_flags & ME_NOWRITE))
			return EACCES;	/* the file is open read-only */
	vm->vm_gen++;
	vm->vm_hint = NULL;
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
			if (va == ent->e_start || (va & L2_OFFSET) == 0)
				pmap_unshare(vm->vm_pmap, va, 1);
			uint64_t *pte = pmap_pte(vm->vm_pmap, va);
			if (pte == NULL || !(*pte & 1))
				continue;
			paddr_t pa = *pte & ATTR_ADDR_MASK;
			int cow = (*pte & ATTR_SW_COW) != 0;
			int fclean = (*pte & ATTR_SW_FCLEAN) != 0;
			/*
			 * Keep the COW mark however prot changes: dropping it
			 * for a read-only prot would let a later write-protect
			 * expose the still-shared page as writable.
			 */
			pmap_enter(vm->vm_pmap, va, pa, prot,
			    (cow ? PMAP_COW : 0) | (fclean ? PMAP_FCLEAN : 0));
		}
	}
	return 0;
}

int
uvm_unmap(struct vmspace *vm, vaddr_t s, vaddr_t e)
{
	int err;

	vm_lock(vm);
	err = uvm_unmap_locked(vm, s, e);
	vm_unlock(vm);
	return err;
}

int
uvm_map(struct vmspace *vm, vaddr_t *vap, size_t len, int prot, int flags,
    struct vnode *vp, off_t off, off_t filesz, int fixed)
{
	int err;

	vm_lock(vm);
	err = uvm_map_locked(vm, vap, len, prot, flags, vp, off, filesz,
	    fixed);
	vm_unlock(vm);
	return err;
}

int
uvm_protect(struct vmspace *vm, vaddr_t s, vaddr_t e, int prot)
{
	int err;

	vm_lock(vm);
	err = uvm_protect_locked(vm, s, e, prot);
	vm_unlock(vm);
	return err;
}

vaddr_t
uvm_sigcode_map(struct vmspace *vm)
{
	vaddr_t va = SIGCODE_VA;

	vm_lock(vm);
	uvm_map_locked(vm, &va, PAGE_SIZE, PROT_READ | PROT_EXEC,
	    ME_SIGCODE | ME_IMMUTABLE, NULL, 0, 0, 1);
	uvm_page_ref(sigcode_pa);
	pmap_enter(vm->vm_pmap, va, sigcode_pa, PROT_READ | PROT_EXEC, 0);
	vm_unlock(vm);
	return va;
}

static int fault_locked(struct vmspace *, vaddr_t, int, int);

/*
 * A fault takes the address-space lock only, shared, also to read a page
 * back from a file or from swap.
 */
int
uvm_fault(struct vmspace *vm, vaddr_t va, int write, int exec)
{
	uint64_t t0 = 0, t1;
	int err;

	if (faultprof.fp_on)
		t0 = fp_now();
	vm_lock_shared(vm);
	if (t0) {
		t1 = fp_now();
		FP_ADD(fp_lock, t1 - t0);
	}
	/*
	 * Swap-in and file reads too run under the shared lock: threads
	 * racing for one page each read into a frame of their own, and the
	 * first to get pm_lock maps it (uvm_swap_in, fault_locked).
	 */
	err = fault_locked(vm, va, write, exec);
	vm_unlock(vm);
	if (t0) {
		FP_ADD(fp_faults, 1);
		FP_ADD(fp_total, fp_now() - t0);
	}
	return err;
}

/*
 * A page for a fault.  Waiting for one (the pagedaemon has to swap
 * something out) must not keep the address-space lock: the pagedaemon
 * skips locked address spaces, and the faulting process is often the
 * one whose pages have to go (swaptest died of SIGSEGV after the 10 s
 * no-progress limit).  The lock is let go only when the fault is its
 * sole holder: nested callers (fork, futex, ptrace) walk map entries
 * across the call.  Callers revalidate with vm_gen and the PTE.
 */
paddr_t
uvm_fault_page_alloc(struct vmspace *vm, int flags)
{
	paddr_t pa;
	int depth;

	extern size_t swap_lowat;

	/* no memory pressure: the plain allocator, no lock juggling */
	if (uvm_page_nfree() > swap_lowat &&
	    (pa = uvm_pages_alloc(0, flags)) != 0)
		return pa;
	if (vm_lock_depth(vm) != 1)
		return uvm_page_alloc_wait(flags);
	depth = vm_lock_release_all(vm);
	pa = uvm_page_alloc_wait(flags);
	vm_lock_reacquire(vm, depth);
	return pa;
}

/*
 * Fault-around for file-backed private mappings (program text, data,
 * mmap'd files).  One fault maps the run of untouched pages around va,
 * inside one aligned 64 KiB window, the entry and the file: the buffer
 * cache's pages where the file system gives them out (vop_getpages),
 * else private copies, read with one read into a contiguous block.  Pages past the file's end are left to the zero-fill path.
 * Returns 0 when va got mapped, -1 to fall back to the single-page path
 * (no contiguous block free, or a lone page).
 */
#define FA_PAGES	16
#define fault_around_maps	faultprof.fp_famaps
#define fault_around_runs	faultprof.fp_faruns

static int
fault_around(struct vmspace *vm, struct vm_map_entry *e, vaddr_t va)
{
	vaddr_t ws = va & ~((vaddr_t)FA_PAGES * PAGE_SIZE - 1);
	vaddr_t we = ws + FA_PAGES * PAGE_SIZE;
	vaddr_t fend = e->e_start + round_page((vaddr_t)e->e_filesz);
	vaddr_t s, end;
	uint64_t *pte;
	size_t n, bytes, resid;
	paddr_t blk;
	int order, err;

	extern size_t swap_lowat;

	/* under memory pressure read only what was asked for */
	if (!fault_around_on ||
	    uvm_page_nfree() < 2 * swap_lowat)
		return -1;
	if (ws < e->e_start)
		ws = e->e_start;
	if (we > e->e_end)
		we = e->e_end;
	if (we > fend)
		we = fend;
	/* the run of empty PTEs around va (a swapped or mapped page ends it) */
	for (s = va; s > ws; s -= PAGE_SIZE) {
		pte = pmap_pte_raw(vm->vm_pmap, s - PAGE_SIZE);
		if (pte && *pte != 0)
			break;
	}
	for (end = va + PAGE_SIZE; end < we; end += PAGE_SIZE) {
		pte = pmap_pte_raw(vm->vm_pmap, end);
		if (pte && *pte != 0)
			break;
	}
	n = (end - s) / PAGE_SIZE;

	/*
	 * Pages the file system has cached are mapped as they are, read-only
	 * and copy-on-write: no copy, and one page for everybody running the
	 * same program.  Not the file's last, partial page: what follows the
	 * data in it must read as zeros.
	 */
	off_t foff = e->e_off + (off_t)(s - e->e_start);
	if (e->e_vp->v_op->vop_getpages != NULL && (foff & PAGE_MASK) == 0 &&
	    va + PAGE_SIZE <= e->e_start + (vaddr_t)e->e_filesz) {
		paddr_t pas[FA_PAGES];
		uint64_t skipped;
		int want = MIN((off_t)n, (e->e_filesz -
		    (off_t)(s - e->e_start)) / (off_t)PAGE_SIZE), got, done;

		vref(e->e_vp);
		curproc->p_faultio++;
		got = vopw_getpages(e->e_vp, foff, want, pas);
		curproc->p_faultio--;
		vrele_deferred(e->e_vp);
		if (got > 0) {
			pmap_prepare(vm->vm_pmap, s);
			spin_lock(&vm->vm_pmap->pm_lock);
			done = pmap_enter_new(vm->vm_pmap, s, pas, got,
			    e->e_prot, PMAP_FCLEAN | PMAP_COW, &skipped);
			vm->vm_rss += done;
			spin_unlock(&vm->vm_pmap->pm_lock);
			for (int i = 0; i < got; i++)
				if (skipped & (1ULL << i))
					uvm_page_unref(pas[i]);
			__atomic_add_fetch(&fault_around_maps, done,
			    __ATOMIC_RELAXED);
			__atomic_add_fetch(&fault_around_runs, 1,
			    __ATOMIC_RELAXED);
			if (s + (vaddr_t)got * PAGE_SIZE > va)
				return 0;
			/* a hole before va: copy from there on */
			s += (vaddr_t)got * PAGE_SIZE;
			n = (end - s) / PAGE_SIZE;
		}
	}
	if (n < 2)
		return -1;
	for (order = 0; (1UL << order) < n; order++)
		;
	if ((blk = uvm_pages_alloc(order, 0)) == 0)
		return -1;
	uvm_pages_split(blk, order);
	bytes = MIN((off_t)(n * PAGE_SIZE), e->e_filesz - (off_t)(s - e->e_start));
	vref(e->e_vp);
	curproc->p_faultio++;	/* see vfs_vops.c */
	err = vn_rdwr(UIO_READ, e->e_vp, (void *)PHYS_TO_DMAP(blk), bytes,
	    e->e_off + (s - e->e_start), &resid);
	curproc->p_faultio--;
	vrele_deferred(e->e_vp);	/* the address-space lock is held */
	if (err == 0)
		memset((char *)PHYS_TO_DMAP(blk) + (bytes - resid), 0,
		    n * PAGE_SIZE - (bytes - resid));
	if (err == 0)
		pmap_prepare(vm->vm_pmap, s);	/* one L3 table: s..end is 64 KiB aligned */
	spin_lock(&vm->vm_pmap->pm_lock);
	for (size_t i = 0; i < (1UL << order); i++) {
		paddr_t pa = blk + i * PAGE_SIZE;
		vaddr_t pva = s + i * PAGE_SIZE;

		/*
		 * The read slept and other threads fault beside us (the
		 * address-space lock is shared): map only what is still empty.
		 */
		pte = i < n ? pmap_pte_raw(vm->vm_pmap, pva) : NULL;
		if (err || i >= n || (pte && *pte != 0)) {
			uvm_page_free_pa(pa);
			continue;
		}
		pmap_enter(vm->vm_pmap, pva, pa, e->e_prot, PMAP_FCLEAN);
		vm->vm_rss++;
		fault_around_maps++;
	}
	spin_unlock(&vm->vm_pmap->pm_lock);
	fault_around_runs++;
	return err ? err : 0;
}

/*
 * Fault-ahead for zero-filled memory.  A process that touches it page by
 * page, in order (the page before va is there), gets several pages for
 * one fault: as many as va is aligned to, up to 16, so the run grows 1, 1,
 * 2, 4, 8, 16, 16...  and memory touched here and there costs no more
 * than it did.  Returns 0 when va got mapped, -1 for the one-page path.
 */
static int
zero_around(struct vmspace *vm, struct vm_map_entry *e, vaddr_t va)
{
	pmap_t pm = vm->vm_pmap;
	uint64_t *pte, skipped;
	int n = 1, max, order = 0, done;
	paddr_t blk, pas[FA_PAGES];

	extern size_t swap_lowat;

	if (!fault_around_on || (va & PAGE_SIZE) != 0 || va == e->e_start ||
	    (e->e_flags & (ME_SHARED | ME_SIGCODE)) ||
	    (e->e_vp && va - e->e_start < (vaddr_t)e->e_filesz) ||
	    uvm_page_nfree() < 2 * swap_lowat)
		return -1;
	pte = pmap_pte_raw(pm, va - PAGE_SIZE);
	if (pte == NULL || !(*pte & 1))
		return -1;
	max = MIN((e->e_end - va) / PAGE_SIZE, FA_PAGES);
	while (n * 2 <= max && (va & (2 * (vaddr_t)n * PAGE_SIZE - 1)) == 0) {
		n *= 2;
		order++;
	}
	/* all in one page table; there may be none yet */
	if ((pte = pmap_pte_raw(pm, va)) != NULL)
		for (int i = 0; i < n; i++)
			if (pte[i] != 0)
				return -1;
	if (n < 2 || (blk = uvm_pages_alloc(order, UVM_ZERO)) == 0)
		return -1;
	uvm_pages_split(blk, order);
	for (int i = 0; i < n; i++)
		pas[i] = blk + (paddr_t)i * PAGE_SIZE;
	pmap_prepare(pm, va);
	spin_lock(&pm->pm_lock);
	/* other threads fault beside us: only what is still empty */
	done = pmap_enter_new(pm, va, pas, n, e->e_prot, 0, &skipped);
	vm->vm_rss += done;
	spin_unlock(&pm->pm_lock);
	for (int i = 0; skipped != 0; i++, skipped >>= 1)
		if (skipped & 1)
			uvm_page_free_pa(pas[i]);
	return 0;
}

/*
 * The first touch of 2 MiB (aligned) of plain anonymous memory gets all of
 * it, as one mapping, while memory is plentiful.  The A53's TLB reaches 2 MiB
 * with pages: programs that walk more than that at random spent 15-20% of
 * their time in table walks.  Returns 0 when va got mapped.
 */
int huge_faults_on = 1;		/* kern.1004 */

static int
huge_fault(struct vmspace *vm, struct vm_map_entry *e, vaddr_t va)
{
	const int order = L2_SHIFT - PAGE_SHIFT;
	vaddr_t base = va & ~(vaddr_t)L2_OFFSET;
	size_t total, nfree;
	uint64_t *pte;
	paddr_t blk;

	if (!huge_faults_on || e->e_vp != NULL ||
	    e->e_prot != (PROT_READ | PROT_WRITE) ||
	    (e->e_flags & (ME_SHARED | ME_STACK | ME_SIGCODE | ME_GUARD)) ||
	    base < e->e_start || base + L2_SIZE > e->e_end)
		return -1;
	/* a cheap look before the real one: pages come from the start mostly */
	if ((pte = pmap_pte_raw(vm->vm_pmap, base)) != NULL && (*pte != 0 ||
	    (va > base && pmap_pte_raw(vm->vm_pmap, va - PAGE_SIZE)[0] != 0)))
		return -1;
	uvm_page_stats(&total, &nfree);
	if (nfree < total / 4 || (blk = uvm_pages_alloc(order, UVM_ZERO)) == 0)
		return -1;
	uvm_pages_split(blk, order);
	if (!pmap_enter_huge(vm->vm_pmap, base, blk, e->e_prot)) {
		uvm_pages_unref(blk, order);
		return -1;
	}
	__atomic_add_fetch(&vm->vm_rss, Ln_ENTRIES, __ATOMIC_RELAXED);
	return 0;
}

/*
 * A page of a file mapped MAP_SHARED, which is not there or is written
 * for the first time: the file's shared page (uvm_vnode.c), and the ones
 * after it that are in memory too.
 */
static int
shfile_fault(struct vmspace *vm, struct vm_map_entry *e, vaddr_t va, int write)
{
	pmap_t pm = vm->vm_pmap;
	struct vnode *vp = e->e_vp;
	off_t off = e->e_off + (off_t)(va - e->e_start);
	u_int gen = vm->vm_gen;
	paddr_t pas[FA_PAGES], pa;
	uint64_t *pte, skipped = 0;
	int n, max, err;

	max = MIN(FA_PAGES - (int)((va >> PAGE_SHIFT) & (FA_PAGES - 1)),
	    (e->e_end - va) >> PAGE_SHIFT);
	n = uvn_lookup(vp, off, write ? 1 : max, write, pas);
	if (n == 0) {
		vref(vp);
		/* may let go of the address-space lock, and e go away */
		pa = uvm_fault_page_alloc(vm, 0);
		if (pa == 0)
			err = ENOMEM;
		else if (vm->vm_gen != gen) {
			uvm_page_free_pa(pa);
			vrele_deferred(vp);
			return 0;
		} else
			err = uvn_pagein(vp, off, max, pa);
		if (err == 0)
			n = uvn_lookup(vp, off, write ? 1 : max, write, pas);
		vrele_deferred(vp);
		if (err || n == 0)
			return err;	/* 0: gone again, retry the access */
	}
	pmap_prepare(pm, va);
	spin_lock(&pm->pm_lock);
	pte = pmap_pte_raw(pm, va);
	if (*pte & 1) {
		/* the first write, or another thread was here */
		if (write || (*pte & ATTR_ADDR_MASK) != pas[0]) {
			pa = *pte & ATTR_ADDR_MASK;
			pmap_enter(pm, va, pas[0], e->e_prot,
			    write ? 0 : PMAP_FCLEAN);
			spin_unlock(&pm->pm_lock);
			uvm_page_unref(pa);
			skipped = ~1ULL;
		} else {
			spin_unlock(&pm->pm_lock);
			skipped = ~0ULL;
		}
	} else {
		vm->vm_rss += pmap_enter_new(pm, va, pas, n, e->e_prot,
		    write ? 0 : PMAP_FCLEAN, &skipped);
		spin_unlock(&pm->pm_lock);
	}
	for (int i = 0; i < n; i++)
		if (skipped & (1ULL << i))
			uvm_page_unref(pas[i]);
	return 0;
}

static int
fault_locked(struct vmspace *vm, vaddr_t va, int write, int exec)
{
	struct vm_map_entry *e;
	uint64_t *pte;
	paddr_t pa, npa;

	uint64_t t0 = faultprof.fp_on ? fp_now() : 0, t1;

	va = trunc_page(va);
	e = uvm_lookup(vm, va);
	if (t0) {
		t1 = fp_now();
		FP_ADD(fp_lookup, t1 - t0);
	}
	if (e == NULL || (e->e_flags & ME_GUARD))
		return EFAULT;
	if ((write && !(e->e_prot & PROT_WRITE)) ||
	    (exec && !(e->e_prot & PROT_EXEC)) ||
	    (!write && !exec && !(e->e_prot & (PROT_READ | PROT_EXEC))))
		return EACCES;

	/*
	 * Before any look at the PTE: another thread's fault may be giving
	 * the process its own table right now, and a pointer into the old
	 * one would lead to entries, and pages, that are no longer ours.
	 */
	if (pmap_is_huge(vm->vm_pmap, va))
		return 0;	/* another thread's fault just mapped it */
	if (pmap_is_shared(vm->vm_pmap, va)) {
		/*
		 * The page table is another process's too, since fork.  It
		 * will do as it is for reading a page that is there;
		 * anything else changes it, so get our own.  Only fork
		 * shares it again: it bumps vm_gen, which every path below
		 * that lets go of the address-space lock checks.
		 */
		if (!write) {
			int there;

			spin_lock(&vm->vm_pmap->pm_lock);
			pte = pmap_pte_raw(vm->vm_pmap, va);
			there = pte && (*pte & 1) && (*pte & ATTR_AF);
			spin_unlock(&vm->vm_pmap->pm_lock);
			if (there)
				return 0;	/* it was unshared just now */
		}
		pmap_unshare(vm->vm_pmap, va, 1);
	}
	pte = pmap_pte_raw(vm->vm_pmap, va);
	if (e->e_flags & ME_SHFILE) {
		uint64_t v = pte ? __atomic_load_n(pte, __ATOMIC_RELAXED) : 0;

		if (!(v & 1) || (write && (v & ATTR_SW_FCLEAN)))
			return shfile_fault(vm, e, va, write);
	}
	if (pte && IS_SWP(*pte))
		return uvm_swap_in(vm, va, e, *pte);
	if (pte && (*pte & 1)) {
		pmap_t pm = vm->vm_pmap;
		uint64_t v;

		/*
		 * Other threads fault beside us: read the PTE and change it
		 * under pm_lock only.
		 */
		spin_lock(&pm->pm_lock);
		v = *pte;
		if (!(v & 1)) {
			spin_unlock(&pm->pm_lock);
			return 0;	/* changed under us: retry the access */
		}
		/* the pagedaemon clears the Access Flag to see use */
		if (!(v & ATTR_AF)) {
			v |= ATTR_AF;
			*pte = v;
			dsb_ish();
			pmap_tlb_flush_va(pm, va);
		}
		/* a clean file page written for the first time: now dirty */
		if (write && (v & ATTR_SW_FCLEAN) && !(v & ATTR_SW_COW)) {
			pmap_enter(pm, va, v & ATTR_ADDR_MASK, e->e_prot, 0);
			spin_unlock(&pm->pm_lock);
			return 0;
		}
		/* otherwise it must be a write to a COW page */
		if (!write || !(v & ATTR_SW_COW)) {
			spin_unlock(&pm->pm_lock);
			return 0;	/* spurious (another CPU fixed it) */
		}
		pa = v & ATTR_ADDR_MASK;
		struct vm_page *pg = PHYS_TO_VM_PAGE(pa);
		if (pg && pg->refs == 1) {
			pmap_enter(pm, va, pa, e->e_prot, 0);
			spin_unlock(&pm->pm_lock);
			return 0;
		}
		/* our own reference: the frame stays while we copy it */
		uvm_page_ref(pa);
		spin_unlock(&pm->pm_lock);
		u_int cgen = vm->vm_gen;
		if ((npa = uvm_fault_page_alloc(vm, 0)) == 0) {
			uvm_page_unref(pa);
			return ENOMEM;
		}
		memcpy((void *)PHYS_TO_DMAP(npa), (void *)PHYS_TO_DMAP(pa),
		    PAGE_SIZE);
		/* the wait may have slept, other threads ran: recheck */
		spin_lock(&pm->pm_lock);
		pte = pmap_pte_raw(pm, va);
		if (vm->vm_gen != cgen || pte == NULL || !(*pte & 1) ||
		    (*pte & ATTR_ADDR_MASK) != pa ||
		    !(*pte & ATTR_SW_COW)) {
			spin_unlock(&pm->pm_lock);
			uvm_page_free_pa(npa);
			uvm_page_unref(pa);
			return 0;
		}
		pmap_enter(pm, va, npa, e->e_prot, 0);
		spin_unlock(&pm->pm_lock);
		uvm_page_unref(pa);	/* the PTE's */
		uvm_page_unref(pa);	/* ours */
		return 0;
	}

	/*
	 * The waits below may sleep: another thread may unmap or
	 * remap this range meanwhile, freeing e.  vm_gen is sampled before
	 * the first sleep and rechecked after it (and again after the file
	 * read), so a stale entry is never used.
	 */
	if (e->e_vp && va - e->e_start < (vaddr_t)e->e_filesz &&
	    fault_around(vm, e, va) == 0)
		return 0;
	if (huge_fault(vm, e, va) == 0 || zero_around(vm, e, va) == 0)
		return 0;
	u_int gen = vm->vm_gen;
	if (t0)
		t0 = fp_now();
	if ((npa = uvm_fault_page_alloc(vm, 0)) == 0)
		return ENOMEM;
	if (t0) {
		t1 = fp_now();
		memset((void *)PHYS_TO_DMAP(npa), 0, PAGE_SIZE);
		uint64_t t2 = fp_now();
		FP_ADD(fp_alloc, t2 - t0);
		FP_ADD(fp_zero, t2 - t1);
		FP_ADD(fp_zfod, 1);
	} else
		memset((void *)PHYS_TO_DMAP(npa), 0, PAGE_SIZE);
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
			curproc->p_faultio++;
			err = vn_rdwr(UIO_READ, vp,
			    (void *)PHYS_TO_DMAP(npa), n, e->e_off + rel,
			    &resid);
			curproc->p_faultio--;
			vrele_deferred(vp);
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
	if (t0)
		t0 = fp_now();
	pmap_prepare(vm->vm_pmap, va);	/* may sleep: before pm_lock */
	spin_lock(&vm->vm_pmap->pm_lock);
	pte = pmap_pte_raw(vm->vm_pmap, va);
	if (vm->vm_gen != gen || (pte && *pte != 0)) {
		/* another thread of the process got there first */
		spin_unlock(&vm->vm_pmap->pm_lock);
		uvm_page_free_pa(npa);
		return 0;
	}
	/* a page read from the file stays droppable until written */
	pmap_enter(vm->vm_pmap, va, npa, e->e_prot,
	    e->e_vp && va - e->e_start < (vaddr_t)e->e_filesz ?
	    PMAP_FCLEAN : 0);
	vm->vm_rss++;
	spin_unlock(&vm->vm_pmap->pm_lock);
	if (t0)
		FP_ADD(fp_enter, fp_now() - t0);
	return 0;
}

/*
 * fork: the child gets every page of a private entry.  Resident pages
 * are shared; writable ones become read-only + COW on both sides (the
 * parent's entries are rewritten in place).  Swapped-out pages share the
 * slot.  A table (512 pages) at a time, with one flush of the parent's
 * TLB per table that changed: per page this was two table walks and a
 * broadcast TLB invalidate (0.8 us a page, 79 ms for 384 MiB).  Where
 * 2 MiB hold private memory only, the child does not even get a copy of
 * the table but the table itself (pmap_share).
 */
/*
 * Off by default: on the board a fork + exit child faults its text back in
 * at ~2.2 us a page (file faults still copy out of the buffer cache), which
 * made fork + wait 752 -> 912 us.  Turn it on once file faults map buffer
 * pages directly.  1 leaves clean file pages out of the child.
 */
int fork_skip_clean = 0;

/* Is everything mapped in the 2 MiB from base private memory?  (Around e,
 * which is; entries are sorted.) */
static int
all_private(struct vm_map_entry *e, vaddr_t base)
{
	struct vm_map_entry *o;
	const int special = ME_SHARED | ME_SHFILE | ME_SIGCODE;

	for (o = e; o != NULL && o->e_end > base;
	    o = TAILQ_PREV(o, entrylist, e_list))
		if (o->e_flags & special)
			return 0;
	for (o = e; o != NULL && o->e_start < base + L2_SIZE;
	    o = TAILQ_NEXT(o, e_list))
		if (o->e_flags & special)
			return 0;
	return 1;
}

/* The child gets what the parent has of a shared file mapped. */
static void
fork_shfile(pmap_t opm, pmap_t npm, struct vm_map_entry *e)
{
	for (vaddr_t va = e->e_start; va < e->e_end;) {
		vaddr_t next = (va | L2_OFFSET) + 1;
		uint64_t *ot, *nt = NULL;

		if (next > e->e_end || next == 0)
			next = e->e_end;
		pmap_unshare(opm, va, 1);
		if ((ot = pmap_l3_table(opm, va, 0)) == NULL) {
			va = next;
			continue;
		}
		for (; va < next; va += PAGE_SIZE) {
			unsigned i = (va >> L3_SHIFT) & Ln_ADDR_MASK;
			uint64_t v = ot[i];

			if ((v & ATTR_DESCR_MASK) != L3_PAGE)
				continue;
			uvm_page_ref(v & ATTR_ADDR_MASK);
			if (nt == NULL)
				nt = pmap_l3_table(npm, va, 1);
			nt[i] = v;
		}
	}
	dsb_ish();
}

/* Returns 1 if the parent's TLB still has to be flushed. */
static int
fork_private(pmap_t opm, pmap_t npm, struct vm_map_entry *e)
{
	int flush = 0;

	for (vaddr_t va = e->e_start; va < e->e_end;) {
		vaddr_t next = (va | L2_OFFSET) + 1;
		uint64_t *ot, *nt = NULL;
		int changed = 0;

		if (next > e->e_end || next == 0)
			next = e->e_end;
		if (all_private(e, va & ~(vaddr_t)L2_OFFSET)) {
			flush |= pmap_share(opm, npm, va);
			va = next;
			continue;
		}
		pmap_unshare(opm, va, 1);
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
				/*
				 * An unmodified page of the file (text, read-only
				 * data): the child faults it back from the file if
				 * it ever touches it, which after fork + exec or
				 * fork + exit it doesn't.  As Linux leaves file
				 * mappings out of fork.
				 */
				if (fork_skip_clean && e->e_vp &&
				    (v & ATTR_SW_FCLEAN))
					continue;
				uvm_page_ref(v & ATTR_ADDR_MASK);
				if (v != pte_readonly(v)) {
					v = pte_readonly(v) | ATTR_SW_COW;
					ot[i] = v;
					changed = 1;
				} else if (!(v & ATTR_SW_COW)) {
					/*
					 * Already read-only: only the mark.
					 * Read-only mappings too: mprotect
					 * may make one writable, and then
					 * parent and child would write to
					 * the same page.
					 */
					v |= ATTR_SW_COW;
					ot[i] = v;
				}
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
	return flush;
}

struct vmspace *
uvmspace_fork(struct vmspace *old)
{
	struct vmspace *vm = uvmspace_alloc();
	struct vm_map_entry *e, *n;
	int flush = 0;

	/*
	 * The swap-out path drops this address-space lock around its disk
	 * write: fork may copy a swap marker whose write is still running.
	 * The child takes a reference to the busy slot (uvm_swap_ref), and
	 * waits for it like the parent when it faults; if the write fails,
	 * the slot stays the child's, marked bad (uvm_swap_in gives EIO).
	 */
	vm_lock(old);
	vm->vm_daddr = old->vm_daddr;
	vm->vm_dend = old->vm_dend;
	vm->vm_taddr = old->vm_taddr;
	TAILQ_FOREACH(e, &old->vm_entries, e_list) {
		n = entry_alloc();
		*n = *e;
		if (n->e_vp)
			e_vref(n);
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
					fault_locked(old, va, 0, 0);
					if (!pmap_extract(old->vm_pmap, va, &pa))
						continue;	/* fault failed: leave hole */
				}
				pa = trunc_page(pa);
				uvm_page_ref(pa);
				pmap_enter(vm->vm_pmap, va, pa, e->e_prot, 0);
			}
			continue;
		}
		if (e->e_flags & ME_SHFILE) {
			fork_shfile(old->vm_pmap, vm->vm_pmap, e);
			continue;
		}
		flush |= fork_private(old->vm_pmap, vm->vm_pmap, e);
	}
	/* the parent's other threads may write through their TLBs till here */
	if (flush)
		pmap_tlb_flush_asid(old->vm_pmap);
	old->vm_gen++;		/* its page tables may be shared now */
	vm->vm_pmap->pm_resident = old->vm_pmap->pm_resident;
	vm->vm_hint = NULL;
	shmfork(old, vm);	/* wave1-ipc; shm_mtx */
	vm_unlock(old);
	return vm;
}

void
uvmspace_free(struct vmspace *vm)
{
	struct vm_map_entry *e;

	if (__atomic_sub_fetch(&vm->vm_refs, 1, __ATOMIC_ACQ_REL) > 0)
		return;
	shmexit(vm);		/* wave1-ipc; shm_mtx */
	pmap_drop_all_shared(vm->vm_pmap);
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
 * ldtr/sttr).  Returns 0 if resolved, or the signal a user program gets.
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
	int err = EFAULT;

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
	/* past the end of a mapped file, or it can't be read */
	return err == ENXIO || err == EIO ? SIGBUS : SIGSEGV;
}
