#include <sys/systm.h>
#include <sys/proc.h>
#include <machine/cpu.h>
#include <uvm/uvm_extern.h>

int	_copyin(const void *, void *, size_t, vaddr_t *);
int	_copyout(const void *, void *, size_t, vaddr_t *);
int	_copyinstr(const void *, void *, size_t, size_t *, vaddr_t *);

static int
uok(const void *u, size_t len)
{
	vaddr_t a = (vaddr_t)u;
	return a + len >= a && a + len <= VM_MAXUSER_ADDRESS;
}

int
copyin(const void *u, void *k, size_t len)
{
	if (!uok(u, len))
		return EFAULT;
	return _copyin(u, k, len, &curproc->p_onfault);
}

int
copyout(const void *k, void *u, size_t len)
{
	if (!uok(u, len))
		return EFAULT;
	return _copyout(k, u, len, &curproc->p_onfault);
}

int
copyinstr(const void *u, void *k, size_t len, size_t *done)
{
	vaddr_t a = (vaddr_t)u;

	if (a >= VM_MAXUSER_ADDRESS)
		return EFAULT;
	if (len > VM_MAXUSER_ADDRESS - a)
		len = VM_MAXUSER_ADDRESS - a;
	return _copyinstr(u, k, len, done, &curproc->p_onfault);
}

int
copyoutstr(const void *k, void *u, size_t len, size_t *done)
{
	size_t n = strnlen(k, len);
	int err;

	if (n == len)
		return ENAMETOOLONG;
	err = copyout(k, u, n + 1);
	if (done)
		*done = n + 1;
	return err;
}
