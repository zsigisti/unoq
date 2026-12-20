/*
 * System V shared memory, after OpenBSD's sysv_shm.c.  A segment owns
 * its zero-filled frames (one reference each); shmat() maps them as a
 * ME_SHARED entry and takes one more reference per page, so fork(),
 * munmap() and exit work through the normal uvm paths.  The attachments
 * of an address space live in vm_shm, which uvmspace_fork() copies
 * (shmfork) and uvmspace_free() drops (shmexit), as in OpenBSD.
 */
#include <sys/systm.h>
#include <sys/malloc.h>
#include <sys/proc.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/ipc.h>
#include <sys/shm.h>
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

static struct shmseg *
shm_find(int shmid)
{
	int ix = IPCID_TO_IX(shmid);
	struct shmseg *s;

	if (ix < 0 || ix >= SHMMNI || (s = shmsegs[ix]) == NULL)
		return NULL;
	if (s->ds.shm_perm.seq != IPCID_TO_SEQ(shmid))
		return NULL;
	return s;
}

static void
shm_free(int ix)
{
	struct shmseg *s = shmsegs[ix];

	for (size_t i = 0; i < s->npages; i++)
		uvm_page_unref(s->pages[i]);
	shm_committed -= s->npages;
	free(s->pages, M_DEVBUF, s->npages * sizeof(paddr_t));
	free(s, M_DEVBUF, sizeof(*s));
	shmsegs[ix] = NULL;
}

static void
shm_detached(int shmid, struct proc *p)
{
	struct shmseg *s = shm_find(shmid);

	if (s == NULL)
		return;
	s->nattch--;
	s->ds.shm_nattch = (shmatt_t)MIN(s->nattch, 0x7fff);
	s->ds.shm_dtime = sysv_now();
	if (p)
		s->ds.shm_lpid = p->p_p->ps_pid;
	if (s->nattch == 0 && s->removed)
		shm_free(IPCID_TO_IX(shmid));
}

int
sys_shmget(struct proc *p, uint64_t *args, register_t *retval)
{
	key_t key = (key_t)args[0];
	size_t size = (size_t)args[1];
	int flg = (int)args[2], mode = flg & ACCESSPERMS, ix, err;
	struct shmseg *s;

	if (key != IPC_PRIVATE) {
		for (ix = 0; ix < SHMMNI; ix++) {
			s = shmsegs[ix];
			if (s && !s->removed && s->ds.shm_perm.key == key)
				break;
		}
		if (ix < SHMMNI) {
			if ((flg & (IPC_CREAT | IPC_EXCL)) ==
			    (IPC_CREAT | IPC_EXCL))
				return EEXIST;
			if ((err = ipcperm(p->p_ucred, &s->ds.shm_perm,
			    mode)) != 0)
				return err;
			if (size && size > (size_t)s->ds.shm_segsz)
				return EINVAL;
			retval[0] = IXSEQ_TO_IPCID(ix, s->ds.shm_perm);
			return 0;
		}
		if (!(flg & IPC_CREAT))
			return ENOENT;
	}
	if (size < (size_t)shminfo.shmmin || size > (size_t)shminfo.shmmax)
		return EINVAL;
	size_t np = atop(round_page(size));
	if (shm_committed + np > (size_t)shminfo.shmall)
		return ENOMEM;
	for (ix = 0; ix < SHMMNI && shmsegs[ix]; ix++)
		;
	if (ix == SHMMNI)
		return ENOSPC;
	s = malloc(sizeof(*s), M_DEVBUF, M_WAITOK | M_ZERO);
	s->pages = malloc(np * sizeof(paddr_t), M_DEVBUF, M_WAITOK);
	s->npages = np;
	if (shmsegs[ix] != NULL) {	/* malloc slept: slot taken */
		free(s->pages, M_DEVBUF, np * sizeof(paddr_t));
		free(s, M_DEVBUF, sizeof(*s));
		return EAGAIN;
	}
	shmsegs[ix] = s;
	shm_committed += np;
	for (size_t i = 0; i < np; i++)
		s->pages[i] = uvm_page_alloc_pa(UVM_ZERO);
	s->ds.shm_perm.key = key;
	s->ds.shm_perm.cuid = s->ds.shm_perm.uid = p->p_ucred->cr_uid;
	s->ds.shm_perm.cgid = s->ds.shm_perm.gid = p->p_ucred->cr_gid;
	s->ds.shm_perm.mode = mode;
	s->ds.shm_perm.seq = shmseq[ix] = (shmseq[ix] + 1) & 0x7fff;
	s->ds.shm_segsz = (int)size;
	s->ds.shm_cpid = p->p_p->ps_pid;
	s->ds.shm_ctime = sysv_now();
	retval[0] = IXSEQ_TO_IPCID(ix, s->ds.shm_perm);
	return 0;
}

int
sys_shmat(struct proc *p, uint64_t *args, register_t *retval)
{
	int shmid = (int)args[0], flg = (int)args[2], err, slot, prot;
	vaddr_t va = (vaddr_t)args[1];
	struct vmspace *vm = p->p_vmspace;
	struct shmmap *sm;
	struct shmseg *s;
	size_t len;

	if ((s = shm_find(shmid)) == NULL || s->removed)
		return EINVAL;
	if ((err = ipcperm(p->p_ucred, &s->ds.shm_perm,
	    (flg & SHM_RDONLY) ? IPC_R : IPC_R | IPC_W)) != 0)
		return err;
	if ((sm = vm->vm_shm) == NULL) {
		sm = malloc(sizeof(*sm), M_DEVBUF, M_WAITOK | M_ZERO);
		for (int i = 0; i < SHMSEG; i++)
			sm->ent[i].shmid = -1;
		vm->vm_shm = sm;
	}
	for (slot = 0; slot < SHMSEG && sm->ent[slot].shmid != -1; slot++)
		;
	if (slot == SHMSEG)
		return EMFILE;
	len = ptoa(s->npages);
	prot = (flg & SHM_RDONLY) ? PROT_READ : PROT_READ | PROT_WRITE;
	if (va) {
		if (flg & SHM_RND)
			va &= ~((vaddr_t)SHMLBA - 1);
		else if (va & (SHMLBA - 1))
			return EINVAL;
	}
	if ((err = uvm_map(vm, &va, len, prot, ME_SHARED, NULL, 0, 0,
	    va != 0)) != 0)
		return err;
	if ((s = shm_find(shmid)) == NULL || s->removed) {
		uvm_unmap(vm, va, va + len);	/* went away while we slept */
		return EIDRM;
	}
	vm_lock(vm);
	for (size_t i = 0; i < s->npages; i++) {
		uvm_page_ref(s->pages[i]);
		pmap_enter(vm->vm_pmap, va + ptoa(i), s->pages[i], prot, 0);
	}
	vm_unlock(vm);
	sm->ent[slot].va = va;
	sm->ent[slot].shmid = shmid;
	sm->nent++;
	s->nattch++;
	s->ds.shm_nattch = (shmatt_t)MIN(s->nattch, 0x7fff);
	s->ds.shm_lpid = p->p_p->ps_pid;
	s->ds.shm_atime = sysv_now();
	retval[0] = va;
	return 0;
}

int
sys_shmdt(struct proc *p, uint64_t *args, register_t *retval)
{
	vaddr_t va = (vaddr_t)args[0];
	struct shmmap *sm = p->p_vmspace->vm_shm;
	struct shmseg *s;
	int i;

	if (sm == NULL)
		return EINVAL;
	for (i = 0; i < SHMSEG; i++)
		if (sm->ent[i].shmid != -1 && sm->ent[i].va == va)
			break;
	if (i == SHMSEG)
		return EINVAL;
	if ((s = shm_find(sm->ent[i].shmid)) != NULL)
		uvm_unmap(p->p_vmspace, va, va + ptoa(s->npages));
	shm_detached(sm->ent[i].shmid, p);
	sm->ent[i].shmid = -1;
	sm->nent--;
	return 0;
}

int
sys_shmctl(struct proc *p, uint64_t *args, register_t *retval)
{
	int shmid = (int)args[0], cmd = (int)args[1], err;
	void *ubuf = (void *)args[2];
	struct shmseg *s;
	struct shmid_ds ds;

	if ((s = shm_find(shmid)) == NULL)
		return EINVAL;
	switch (cmd) {
	case IPC_STAT:
		if ((err = ipcperm(p->p_ucred, &s->ds.shm_perm, IPC_R)) != 0)
			return err;
		ds = s->ds;
		ds.shm_internal = NULL;
		return copyout(&ds, ubuf, sizeof(ds));
	case IPC_SET:
		if ((err = ipcperm(p->p_ucred, &s->ds.shm_perm, IPC_M)) != 0)
			return err;
		if ((err = copyin(ubuf, &ds, sizeof(ds))) != 0)
			return err;
		s->ds.shm_perm.uid = ds.shm_perm.uid;
		s->ds.shm_perm.gid = ds.shm_perm.gid;
		s->ds.shm_perm.mode = (s->ds.shm_perm.mode & ~ACCESSPERMS) |
		    (ds.shm_perm.mode & ACCESSPERMS);
		s->ds.shm_ctime = sysv_now();
		return 0;
	case IPC_RMID:
		if ((err = ipcperm(p->p_ucred, &s->ds.shm_perm, IPC_M)) != 0)
			return err;
		s->ds.shm_perm.key = IPC_PRIVATE;
		s->removed = 1;
		s->ds.shm_perm.mode |= 01000;	/* SHMSEG_REMOVED for ipcs */
		if (s->nattch == 0)
			shm_free(IPCID_TO_IX(shmid));
		return 0;
	case SHM_LOCK:
	case SHM_UNLOCK:
		return suser(p);	/* nothing is ever paged out */
	}
	return EINVAL;
}

/* fork: the child inherits every attachment (uvm already shared the pages) */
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
	for (int i = 0; i < SHMSEG; i++)
		if (n->ent[i].shmid != -1 &&
		    (s = shm_find(n->ent[i].shmid)) != NULL) {
			s->nattch++;
			s->ds.shm_nattch = (shmatt_t)MIN(s->nattch, 0x7fff);
		}
}

/* exit/exec: the address space is going; uvm unmaps the pages itself */
void
shmexit(struct vmspace *vm)
{
	struct shmmap *sm = vm->vm_shm;

	if (sm == NULL)
		return;
	for (int i = 0; i < SHMSEG; i++)
		if (sm->ent[i].shmid != -1)
			shm_detached(sm->ent[i].shmid, NULL);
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
	for (int i = 0; i < SHMMNI; i++)
		if (shmsegs[i]) {
			ds[i] = shmsegs[i]->ds;
			ds[i].shm_internal = NULL;
		}
	err = sysvipc_dump(uold, oldlen, &shminfo, sizeof(shminfo), ds,
	    sizeof(*ds), SHMMNI);
	free(ds, M_TEMP, SHMMNI * sizeof(*ds));
	return err;
}
