/* mmap and friends. */
#include <sys/systm.h>
#include <sys/malloc.h>
#include <sys/proc.h>
#include <sys/pledge.h>
#include <sys/file.h>
#include <sys/filedesc.h>
#include <sys/vnode.h>
#include <sys/mman.h>
#include <machine/cpu.h>
#include <uvm/uvm_extern.h>

/* far enough for a 512 GiB address space; page tables of files stay small */
#define SHFILE_MAX	((off_t)1 << 42)

#define SYSARGS	struct proc *p, uint64_t *args, register_t *retval

/* W^X, as on OpenBSD: only for programs marked as needing it */
int
uvm_wxbad(struct proc *p, int prot)
{
	return (prot & (PROT_WRITE | PROT_EXEC)) == (PROT_WRITE | PROT_EXEC) &&
	    !(p->p_p->ps_flags & PS_WXNEEDED);
}

int
sys_mmap(SYSARGS)
{
	vaddr_t addr = (vaddr_t)args[0];
	size_t len = (size_t)args[1];
	int prot = (int)args[2], flags = (int)args[3], fd = (int)args[4];
	off_t pos = (off_t)args[5];
	struct vnode *vp = NULL;
	struct file *fp = NULL;	/* held until the mapping holds vp */
	off_t filesz = 0;
	int me = 0, err;
	vaddr_t pageoff;

	if (len == 0)
		return EINVAL;
	/*
	 * An offset inside a page is allowed (OpenBSD, and ld.so relies on
	 * it): map from the page start and return the address of the byte.
	 * A fixed address must sit at the same offset in its page.
	 */
	pageoff = pos & PAGE_MASK;
	if ((flags & MAP_FIXED) && (addr & PAGE_MASK) != pageoff)
		return EINVAL;
	pos -= pageoff;
	len += pageoff;
	addr -= (flags & MAP_FIXED) ? pageoff : (addr & PAGE_MASK);
	if (uvm_wxbad(p, prot))
		return ENOTSUP;
	if ((err = pledge_protexec(p, prot)) != 0)
		return err;
	if (len > VM_MAXUSER_ADDRESS)
		return ENOMEM;
	if (flags & MAP_ANON) {
		if (fd != -1 || pos != 0)
			return EINVAL;
		if (flags & MAP_SHARED)
			me |= ME_SHARED;
	} else {
		struct vattr va;
		if ((fp = fd_getfile(p->p_fd, fd)) == NULL)
			return EBADF;
		err = 0;
		vp = fp->f_type == DTYPE_VNODE ? fp->f_data : NULL;
		if (vp == NULL || vp->v_type != VREG)
			err = ENODEV;
		else if (!(fp->f_flag & FREAD))
			err = EACCES;
		else if ((flags & MAP_SHARED) && (prot & PROT_WRITE) &&
		    !(fp->f_flag & FWRITE))
			err = EACCES;
		else
			err = VOP(vp, getattr)(vp, &va);
		if (err) {
			FRELE(fp, p);
			return err;
		}
		filesz = va.va_size > pos ? va.va_size - pos : 0;
		if ((off_t)len < filesz)
			filesz = len;
		if (flags & MAP_SHARED) {
			if (pos < 0 || pos > SHFILE_MAX - (off_t)len)
				err = EOVERFLOW;
			me |= ME_SHFILE;
			if (!(fp->f_flag & FWRITE))
				me |= ME_NOWRITE;
		}
		if (err) {
			FRELE(fp, p);
			return err;
		}
	}
	if (flags & MAP_STACK)
		me |= ME_STACK;
	/*
	 * One hold of the lock for "is it free" and the mapping: MAP_FIXED
	 * takes away what is there, and another thread's mmap in between
	 * put its memory there.  realloc() extends blocks this way, so
	 * threaded programs lost each other's data.
	 */
	vm_lock(p->p_vmspace);
	if ((flags & MAP_FIXED) && (flags & __MAP_NOREPLACE) &&
	    !uvm_range_free(p->p_vmspace, addr, addr + round_page(len)))
		err = EEXIST;
	else
		err = uvm_map(p->p_vmspace, &addr, len, prot, me, vp, pos,
		    filesz, (flags & MAP_FIXED) != 0);
	vm_unlock(p->p_vmspace);
	if (fp != NULL)
		FRELE(fp, p);
	if (err)
		return err;
	retval[0] = addr + pageoff;
	return 0;
}

int
sys_munmap(SYSARGS)
{
	vaddr_t addr = (vaddr_t)args[0];
	size_t len = (size_t)args[1];

	if ((addr & PAGE_MASK) || len == 0 || addr + len < addr ||
	    addr + len > VM_MAXUSER_ADDRESS)
		return EINVAL;
	return uvm_unmap(p->p_vmspace, addr, addr + len);
}

int
sys_mprotect(SYSARGS)
{
	vaddr_t addr = (vaddr_t)args[0];
	size_t len = (size_t)args[1];
	int prot = (int)args[2], err;

	if (addr & PAGE_MASK)
		return EINVAL;
	if (uvm_wxbad(p, prot))
		return ENOTSUP;
	if ((err = pledge_protexec(p, prot)) != 0)
		return err;
	if (addr + len < addr || addr + len > VM_MAXUSER_ADDRESS)
		return EINVAL;
	return uvm_protect(p->p_vmspace, addr, addr + len, prot);
}

int
sys_madvise(SYSARGS)
{
	return 0;
}

int
sys_minherit(SYSARGS)
{
	return 0;
}

/* Changes made through shared file mappings reach the file, MS_SYNC: the disk. */
int
sys_msync(SYSARGS)
{
	struct vmspace *vm = p->p_vmspace;
	vaddr_t va = (vaddr_t)args[0], end;
	size_t len = round_page((size_t)args[1]);
	int flags = (int)args[2], err = 0;
	char *buf;

	if ((va & PAGE_MASK) || (flags & ~(MS_ASYNC | MS_SYNC | MS_INVALIDATE)) ||
	    (flags & (MS_ASYNC | MS_SYNC)) == (MS_ASYNC | MS_SYNC) ||
	    va + len < va || va + len > VM_MAXUSER_ADDRESS)
		return EINVAL;
	end = va + len;
	buf = malloc(PAGE_SIZE, M_TEMP, M_WAITOK);
	while (va < end && err == 0) {
		struct vm_map_entry *e;
		struct vnode *vp = NULL;
		off_t from = 0, to = 0;

		vm_lock_shared(vm);
		if ((e = uvm_lookup(vm, va)) == NULL)
			err = ENOMEM;
		else {
			vaddr_t next = MIN(end, e->e_end);

			if (e->e_flags & ME_SHFILE) {
				vp = e->e_vp;
				vref(vp);
				from = e->e_off + (off_t)(va - e->e_start);
				to = from + (off_t)(next - va);
			}
			va = next;
		}
		vm_unlock(vm);
		if (vp == NULL)
			continue;
		err = vopw_flushpages(vp, from, to, buf);
		if (err == 0 && (flags & MS_SYNC) && VOP(vp, fsync))
			err = VOP(vp, fsync)(vp);
		vrele(vp);
	}
	free(buf, M_TEMP, PAGE_SIZE);
	return err;
}

int
sys_mlock(SYSARGS)
{
	return 0;
}

int
sys_mimmutable(SYSARGS)
{
	return 0;
}

/* break(): grow/shrink the data segment. */
int
sys_obreak(SYSARGS)
{
	struct vmspace *vm = p->p_vmspace;
	vaddr_t nend = round_page((vaddr_t)args[0]), oend;
	int err = 0;

	vm_lock(vm);
	oend = vm->vm_dend;
	if (nend < vm->vm_daddr)
		err = EINVAL;
	else if (nend - vm->vm_daddr >
	    p->p_p->ps_rlimit[RLIMIT_DATA].rlim_cur)
		err = ENOMEM;
	else if (nend > oend) {
		vaddr_t va = oend;
		err = uvm_map(vm, &va, nend - oend, PROT_READ | PROT_WRITE,
		    0, NULL, 0, 0, 1);
	} else if (nend < oend)
		err = uvm_unmap(vm, nend, oend);
	if (err == 0)
		vm->vm_dend = nend;
	vm_unlock(vm);
	return err;
}
