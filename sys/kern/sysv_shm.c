/*
 * System V shared memory, after OpenBSD's sysv_shm.c.  A segment owns
 * its zero-filled frames (one reference each); shmat() maps them as a
 * ME_SHARED entry and takes one more reference per page, so fork(),
 * munmap() and exit work through the normal uvm paths.  The attachments
 * of an address space live in vm_shm, which uvmspace_fork() copies
 * (shmfork) and uvmspace_free() drops (shmexit), as in OpenBSD.
 *
 * Locking: the segment table, every segment's fields and the commit
 * count are under shm_mtx (a spin mutex: shmfork runs under the address
 * space lock); nothing sleeps or takes vm_lock with it held.  An
 * address space's vm_shm changes under its vm_lock.  A segment is freed
 * once removed and detached everywhere, after it left the table.
 */
#include <sys/systm.h>
#include <sys/malloc.h>
#include <sys/proc.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <sys/mutex.h>
#include <machine/cpu.h>
#include <uvm/uvm_extern.h>

#define SHMMNI		128
#define SHMSEG		128
#define SHMALL		(64 * 1024 * 1024 / PAGE_SIZE)

struct shminfo shminfo = {
	SHMALL * PAGE_SIZE,	/* shmmax */
	1,			/* shmmin */
	SHMMNI,
	SHMSEG,
	SHMALL,
};

struct shmseg {
	struct shmid_ds	 ds;
	uint64_t	 nattch;	/* ds.shm_nattch is only a short */
	paddr_t		*pages;
	size_t		 npages;
	int		 removed;
};

struct shmmap {
	int		 nent;
	struct {
		vaddr_t	 va;
		int	 shmid;		/* -1: free slot */
	} ent[SHMSEG];
};

static struct shmseg *shmsegs[SHMMNI];
static u_short shmseq[SHMMNI];
static size_t shm_committed;		/* pages */
static struct mutex shm_mtx = MUTEX_INITIALIZER_FLAGS(IPL_HIGH, "shm", 0);

/* shm_mtx held */
static struct shmseg *
shm_find(int shmid)
{
	int ix = IPCID_TO_IX(shmid);
	struct shmseg *s;

	MUTEX_ASSERT_LOCKED(&shm_mtx);
	if (ix < 0 || ix >= SHMMNI || (s = shmsegs[ix]) == NULL)
		return NULL;
	if (s->ds.shm_perm.seq != IPCID_TO_SEQ(shmid))
		return NULL;
	return s;
}

/* shm_mtx held: take segment ix out; the caller frees it unlocked */
static struct shmseg *
shm_unlink(int ix)
{
	struct shmseg *s = shmsegs[ix];

	MUTEX_ASSERT_LOCKED(&shm_mtx);
	shm_committed -= s->npages;
	shmsegs[ix] = NULL;
	return s;
}

static void
shm_destroy(struct shmseg *s)
{
	if (s == NULL)
		return;
	for (size_t i = 0; i < s->npages; i++)
		uvm_page_unref(s->pages[i]);
	free(s->pages, M_DEVBUF, s->npages * sizeof(paddr_t));
	free(s, M_DEVBUF, sizeof(*s));
}

/* shm_mtx held; returns a segment to destroy unlocked, or NULL */
static struct shmseg *
shm_detached(int shmid, struct proc *p)
{
	struct shmseg *s = shm_find(shmid);

	if (s == NULL)
		return NULL;
	s->nattch--;
	s->ds.shm_nattch = (shmatt_t)MIN(s->nattch, 0x7fff);
	s->ds.shm_dtime = sysv_now();
	if (p)
		s->ds.shm_lpid = p->p_p->ps_pid;
	if (s->nattch == 0 && s->removed)
		return shm_unlink(IPCID_TO_IX(shmid));
	return NULL;
}

int
sys_shmget(struct proc *p, uint64_t *args, register_t *retval)
{
	key_t key = (key_t)args[0];
	size_t size = (size_t)args[1];
	int flg = (int)args[2], mode = flg & ACCESSPERMS, ix, err;
	struct shmseg *s, *ns;
	size_t np;

	mtx_enter(&shm_mtx);
	if (key != IPC_PRIVATE) {
		for (ix = 0; ix < SHMMNI; ix++) {
			s = shmsegs[ix];
			if (s && !s->removed && s->ds.shm_perm.key == key)
				break;
		}
		if (ix < SHMMNI) {
			if ((flg & (IPC_CREAT | IPC_EXCL)) ==
			    (IPC_CREAT | IPC_EXCL))
				err = EEXIST;
			else if ((err = ipcperm(p->p_ucred, &s->ds.shm_perm,
			    mode)) == 0 && size &&
			    size > (size_t)s->ds.shm_segsz)
				err = EINVAL;
			if (err == 0)
				retval[0] = IXSEQ_TO_IPCID(ix, s->ds.shm_perm);
			mtx_leave(&shm_mtx);
			return err;
		}
		if (!(flg & IPC_CREAT)) {
			mtx_leave(&shm_mtx);
			return ENOENT;
		}
	}
	if (size < (size_t)shminfo.shmmin || size > (size_t)shminfo.shmmax) {
		mtx_leave(&shm_mtx);
		return EINVAL;
	}
	np = atop(round_page(size));
	if (shm_committed + np > (size_t)shminfo.shmall) {
		mtx_leave(&shm_mtx);
		return ENOMEM;
	}
	shm_committed += np;		/* reserved while we allocate */
	mtx_leave(&shm_mtx);

	ns = malloc(sizeof(*ns), M_DEVBUF, M_WAITOK | M_ZERO);
	ns->pages = malloc(np * sizeof(paddr_t), M_DEVBUF, M_WAITOK);
	ns->npages = np;
	for (size_t i = 0; i < np; i++)
		ns->pages[i] = uvm_page_alloc_pa(UVM_ZERO);
	ns->ds.shm_perm.key = key;
	ns->ds.shm_perm.cuid = ns->ds.shm_perm.uid = p->p_ucred->cr_uid;
	ns->ds.shm_perm.cgid = ns->ds.shm_perm.gid = p->p_ucred->cr_gid;
	ns->ds.shm_perm.mode = mode;
	ns->ds.shm_segsz = (int)size;
	ns->ds.shm_cpid = p->p_p->ps_pid;
	ns->ds.shm_ctime = sysv_now();

	mtx_enter(&shm_mtx);
	for (ix = 0; ix < SHMMNI && shmsegs[ix]; ix++)
		;
	if (ix == SHMMNI) {
		shm_committed -= np;
		mtx_leave(&shm_mtx);
		shm_destroy(ns);
		return ENOSPC;
	}
	/* (a racing creator of the same key gets its own: as before) */
	ns->ds.shm_perm.seq = shmseq[ix] = (shmseq[ix] + 1) & 0x7fff;
	shmsegs[ix] = ns;
	retval[0] = IXSEQ_TO_IPCID(ix, ns->ds.shm_perm);
	mtx_leave(&shm_mtx);
	return 0;
}

int
sys_shmat(struct proc *p, uint64_t *args, register_t *retval)
{
	int shmid = (int)args[0], flg = (int)args[2], err, slot, prot;
	vaddr_t va = (vaddr_t)args[1];
	struct vmspace *vm = p->p_vmspace;
	struct shmmap *sm, *nsm = NULL;
	struct shmseg *s;
	paddr_t *pages;
	size_t len, npages;

	if (va) {
		if (flg & SHM_RND)
			va &= ~((vaddr_t)SHMLBA - 1);
		else if (va & (SHMLBA - 1))
			return EINVAL;
	}
	prot = (flg & SHM_RDONLY) ? PROT_READ : PROT_READ | PROT_WRITE;
	if (vm->vm_shm == NULL) {
		nsm = malloc(sizeof(*nsm), M_DEVBUF, M_WAITOK | M_ZERO);
		for (int i = 0; i < SHMSEG; i++)
			nsm->ent[i].shmid = -1;
	}
	vm_lock(vm);
	if ((sm = vm->vm_shm) == NULL) {
		sm = vm->vm_shm = nsm;
		nsm = NULL;
	}
	for (slot = 0; slot < SHMSEG && sm->ent[slot].shmid != -1; slot++)
		;
	if (slot == SHMSEG) {
		err = EMFILE;
		goto out;
	}
	/*
	 * Count the attachment first: from then on the segment and its
	 * pages stay until our shm_detached, whatever IPC_RMID does.
	 */
	mtx_enter(&shm_mtx);
	if ((s = shm_find(shmid)) == NULL || s->removed)
		err = EINVAL;
	else
		err = ipcperm(p->p_ucred, &s->ds.shm_perm,
		    (flg & SHM_RDONLY) ? IPC_R : IPC_R | IPC_W);
	if (err) {
		mtx_leave(&shm_mtx);
		goto out;
	}
	s->nattch++;
	s->ds.shm_nattch = (shmatt_t)MIN(s->nattch, 0x7fff);
	s->ds.shm_lpid = p->p_p->ps_pid;
	s->ds.shm_atime = sysv_now();
	pages = s->pages;
	npages = s->npages;
	mtx_leave(&shm_mtx);
	len = ptoa(npages);
	/* uvm_map takes vm_lock again (it nests) */
	if ((err = uvm_map(vm, &va, len, prot, ME_SHARED, NULL, 0, 0,
	    va != 0)) != 0) {
		mtx_enter(&shm_mtx);
		s = shm_detached(shmid, NULL);
		mtx_leave(&shm_mtx);
		vm_unlock(vm);
		shm_destroy(s);
		goto out2;
	}
	for (size_t i = 0; i < npages; i++) {
		uvm_page_ref(pages[i]);
		pmap_prepare(vm->vm_pmap, va + ptoa(i));
		spin_lock(&vm->vm_pmap->pm_lock);
		pmap_enter(vm->vm_pmap, va + ptoa(i), pages[i], prot, 0);
		spin_unlock(&vm->vm_pmap->pm_lock);
	}
	sm->ent[slot].va = va;
	sm->ent[slot].shmid = shmid;
	sm->nent++;
	retval[0] = va;
out:
	vm_unlock(vm);
out2:
	if (nsm)
		free(nsm, M_DEVBUF, sizeof(*nsm));
	return err;
}

int
sys_shmdt(struct proc *p, uint64_t *args, register_t *retval)
{
	vaddr_t va = (vaddr_t)args[0];
	struct vmspace *vm = p->p_vmspace;
	struct shmmap *sm;
	struct shmseg *s, *dead;
	size_t npages = 0;
	int i, shmid;

	vm_lock(vm);
	if ((sm = vm->vm_shm) == NULL) {
		vm_unlock(vm);
		return EINVAL;
	}
	for (i = 0; i < SHMSEG; i++)
		if (sm->ent[i].shmid != -1 && sm->ent[i].va == va)
			break;
	if (i == SHMSEG) {
		vm_unlock(vm);
		return EINVAL;
	}
	shmid = sm->ent[i].shmid;
	mtx_enter(&shm_mtx);
	if ((s = shm_find(shmid)) != NULL)
		npages = s->npages;	/* attached: it can't go meanwhile */
	mtx_leave(&shm_mtx);
	if (npages)
		uvm_unmap(vm, va, va + ptoa(npages));
	sm->ent[i].shmid = -1;
	sm->nent--;
	mtx_enter(&shm_mtx);
	dead = shm_detached(shmid, p);
	mtx_leave(&shm_mtx);
	vm_unlock(vm);
	shm_destroy(dead);
	return 0;
}

int
sys_shmctl(struct proc *p, uint64_t *args, register_t *retval)
{
	int shmid = (int)args[0], cmd = (int)args[1], err;
	void *ubuf = (void *)args[2];
	struct shmseg *s, *dead = NULL;
	struct shmid_ds ds;

	if (cmd == IPC_SET && (err = copyin(ubuf, &ds, sizeof(ds))) != 0)
		return err;
	mtx_enter(&shm_mtx);
	if ((s = shm_find(shmid)) == NULL) {
		mtx_leave(&shm_mtx);
		return EINVAL;
	}
	switch (cmd) {
	case IPC_STAT:
		if ((err = ipcperm(p->p_ucred, &s->ds.shm_perm, IPC_R)) != 0)
			break;
		ds = s->ds;
		ds.shm_internal = NULL;
		mtx_leave(&shm_mtx);
		return copyout(&ds, ubuf, sizeof(ds));
	case IPC_SET:
		if ((err = ipcperm(p->p_ucred, &s->ds.shm_perm, IPC_M)) != 0)
			break;
		s->ds.shm_perm.uid = ds.shm_perm.uid;
		s->ds.shm_perm.gid = ds.shm_perm.gid;
		s->ds.shm_perm.mode = (s->ds.shm_perm.mode & ~ACCESSPERMS) |
		    (ds.shm_perm.mode & ACCESSPERMS);
		s->ds.shm_ctime = sysv_now();
		break;
	case IPC_RMID:
		if ((err = ipcperm(p->p_ucred, &s->ds.shm_perm, IPC_M)) != 0)
			break;
		s->ds.shm_perm.key = IPC_PRIVATE;
		s->removed = 1;
		s->ds.shm_perm.mode |= 01000;	/* SHMSEG_REMOVED for ipcs */
		if (s->nattch == 0)
			dead = shm_unlink(IPCID_TO_IX(shmid));
		break;
	case SHM_LOCK:
	case SHM_UNLOCK:
		err = suser(p);		/* nothing is ever paged out */
		break;
	default:
		err = EINVAL;
	}
	mtx_leave(&shm_mtx);
	shm_destroy(dead);
	return err;
}

/*
 * fork: the child inherits every attachment (uvm already shared the
 * pages).  Under the parent's address-space lock.
 */
void
shmfork(struct vmspace *ovm, struct vmspace *nvm)
{
	struct shmmap *o = ovm->vm_shm, *n;
	struct shmseg *s;

	if (o == NULL || o->nent == 0)
		return;
	n = malloc(sizeof(*n), M_DEVBUF, M_WAITOK);
	*n = *o;
	nvm->vm_shm = n;
	mtx_enter(&shm_mtx);
	for (int i = 0; i < SHMSEG; i++)
		if (n->ent[i].shmid != -1 &&
		    (s = shm_find(n->ent[i].shmid)) != NULL) {
			s->nattch++;
			s->ds.shm_nattch = (shmatt_t)MIN(s->nattch, 0x7fff);
		}
	mtx_leave(&shm_mtx);
}

/* exit/exec: the address space is going; uvm unmaps the pages itself */
void
shmexit(struct vmspace *vm)
{
	struct shmmap *sm = vm->vm_shm;

	if (sm == NULL)
		return;
	for (int i = 0; i < SHMSEG; i++)
		if (sm->ent[i].shmid != -1) {
			struct shmseg *dead;

			mtx_enter(&shm_mtx);
			dead = shm_detached(sm->ent[i].shmid, NULL);
			mtx_leave(&shm_mtx);
			shm_destroy(dead);
		}
	free(sm, M_DEVBUF, sizeof(*sm));
	vm->vm_shm = NULL;
}

int
sysctl_sysvshm(int *mib, u_int namelen, void *uold, size_t *oldlen)
{
	struct shmid_ds *ds;
	int err;

	if (mib != NULL) {		/* kern.shminfo.* */
		int v;
		if (namelen != 1)
			return ENOTDIR;
		switch (mib[0]) {
		case KERN_SHMINFO_SHMMAX: v = shminfo.shmmax; break;
		case KERN_SHMINFO_SHMMIN: v = shminfo.shmmin; break;
		case KERN_SHMINFO_SHMMNI: v = shminfo.shmmni; break;
		case KERN_SHMINFO_SHMSEG: v = shminfo.shmseg; break;
		case KERN_SHMINFO_SHMALL: v = shminfo.shmall; break;
		default: return EOPNOTSUPP;
		}
		return sysctl_out(uold, oldlen, &v, sizeof(v));
	}
	ds = malloc(SHMMNI * sizeof(*ds), M_TEMP, M_WAITOK | M_ZERO);
	mtx_enter(&shm_mtx);
	for (int i = 0; i < SHMMNI; i++)
		if (shmsegs[i]) {
			ds[i] = shmsegs[i]->ds;
			ds[i].shm_internal = NULL;
		}
	mtx_leave(&shm_mtx);
	err = sysvipc_dump(uold, oldlen, &shminfo, sizeof(shminfo), ds,
	    sizeof(*ds), SHMMNI);
	free(ds, M_TEMP, SHMMNI * sizeof(*ds));
	return err;
}
