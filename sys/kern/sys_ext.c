/*
 * ABI fill-ins: syscalls that are cheap on top of what the kernel
 * already has but were left ENOSYS.
 *
 *   break(2)      wires up sys_obreak() from uvm_mmap.c (sbrk(3) works)
 *   closefrom(2)  close every fd >= n
 *   mquery(2)     "would this mmap succeed" probe for ld.so
 *   pathconf(2)   constant POSIX limits, resolved through the VFS
 *   mlock family  mlock() is a no-op (no swap); the rest match it
 *   waitid(2)     POSIX wait status reporting, siginfo flavour of wait4
 *
 * Deliberately not here: getfh/fhopen/fhstat/fhstatfs need a VFS file
 * handle that does not exist; adjtime/adjfreq need clock discipline;
 * acct/quotactl/nfssvc/profil need subsystems; sysarch has no arm64
 * meaning (upstream's sysarch.h is empty).
 */
#include <sys/systm.h>
#include <sys/malloc.h>
#include <sys/proc.h>
#include <sys/file.h>
#include <sys/filedesc.h>
#include <sys/vnode.h>
#include <sys/wait.h>
#include <sys/siginfo.h>
#include <sys/signal.h>
#include <sys/unistd.h>
#include <sys/syslimits.h>
#include <sys/fcntl.h>
#include <sys/mman.h>
#include <sys/buf.h>
#include <sys/time.h>
#include <sys/param.h>
#include <machine/cpu.h>
#include <uvm/uvm_extern.h>

#define SYSARGS	struct proc *p, uint64_t *args, register_t *retval

/* uvm_mmap.c: the real break(2) worker, kept under a different name */
int	sys_obreak(struct proc *, uint64_t *, register_t *);

int
sys_break(SYSARGS)
{
	return sys_obreak(p, args, retval);
}

/* ---- closefrom ---- */

int
sys_closefrom(SYSARGS)
{
	struct filedesc *fdp = p->p_fd;
	int fd = (int)args[0];

	if (fd < 0)
		return EBADF;
	/* close from the top down: fd_lastfile only ever shrinks */
	while (fdp->fd_lastfile >= fd)
		fdclose(p, fdp->fd_lastfile);
	return 0;
}

/* ---- mlock family: no swap, so locking is a no-op like sys_mlock ---- */

int
sys_munlock(SYSARGS)
{
	return 0;
}

int
sys_mlockall(SYSARGS)
{
	int flags = (int)args[0];

	if (flags & ~(MCL_CURRENT | MCL_FUTURE))
		return EINVAL;
	return 0;
}

int
sys_munlockall(SYSARGS)
{
	return 0;
}

/* ---- mquery: validate an mmap(2) without creating it ---- */

/*
 * Mirror uvm_map()'s placement rules (uvm_map.c find_space()): with
 * MAP_FIXED the range must not hit ME_IMMUTABLE (uvm_unmap's EPERM);
 * without it some len-sized gap must exist below the stack.
 */
static int mquery_space_locked(struct vmspace *, vaddr_t, size_t, int);

static int
mquery_space(struct vmspace *vm, vaddr_t addr, size_t len, int fixed)
{
	int err;

	vm_lock(vm);
	err = mquery_space_locked(vm, addr, len, fixed);
	vm_unlock(vm);
	return err;
}

static int
mquery_space_locked(struct vmspace *vm, vaddr_t addr, size_t len, int fixed)
{
	struct vm_map_entry *ent;
	vaddr_t va;

	len = round_page(len);
	if (fixed) {
		TAILQ_FOREACH(ent, &vm->vm_entries, e_list) {
			if (ent->e_end <= addr)
				continue;
			if (ent->e_start >= addr + len)
				break;
			if (ent->e_flags & ME_IMMUTABLE)
				return EPERM;
		}
		return 0;
	}
	va = addr ? round_page(addr) : MMAP_BASE;
	if (va < VM_MIN_ADDRESS)
		va = VM_MIN_ADDRESS;
	TAILQ_FOREACH(ent, &vm->vm_entries, e_list) {
		if (ent->e_end <= va)
			continue;
		if (ent->e_start >= va + len)
			break;
		va = ent->e_end;
	}
	if (va + len > USRSTACK - MAXSSIZ)
		return ENOMEM;
	return 0;
}

int
sys_mquery(SYSARGS)
{
	vaddr_t addr = (vaddr_t)args[0];
	size_t len = (size_t)args[1];
	int prot = (int)args[2], flags = (int)args[3], fd = (int)args[4];
	off_t pos = (off_t)args[5];
	size_t pageoff;

	if (len == 0)
		return EINVAL;
	pageoff = pos & PAGE_MASK;
	if ((flags & MAP_FIXED) && (addr & PAGE_MASK) != pageoff)
		return EINVAL;
	pos -= pageoff;
	len += pageoff;
	addr -= (flags & MAP_FIXED) ? pageoff : (addr & PAGE_MASK);
	if ((prot & PROT_WRITE) && (prot & PROT_EXEC))
		return ENOTSUP;
	if (len > VM_MAXUSER_ADDRESS)
		return ENOMEM;
	if (flags & MAP_ANON) {
		if (fd != -1 || pos != 0)
			return EINVAL;
	} else {
		struct file *fp = fd_getfile(p->p_fd, fd);
		struct vnode *vp;

		if (fp == NULL)
			return EBADF;
		if (fp->f_type != DTYPE_VNODE)
			return ENODEV;
		vp = fp->f_data;
		if (vp->v_type != VREG)
			return ENODEV;
		if (!(fp->f_flag & FREAD))
			return EACCES;
		if ((flags & MAP_SHARED) && (prot & PROT_WRITE) &&
		    !(fp->f_flag & FWRITE))
			return EACCES;
	}
	return mquery_space(p->p_vmspace, addr, len,
	    (flags & MAP_FIXED) != 0);
}

/* ---- pathconf ---- */

static int
pathconf_value(int name, long *val)
{
	switch (name) {
	case _PC_LINK_MAX:		*val = LINK_MAX; break;
	case _PC_MAX_CANON:		*val = MAX_CANON; break;
	case _PC_MAX_INPUT:		*val = MAX_INPUT; break;
	case _PC_NAME_MAX:		*val = NAME_MAX; break;
	case _PC_PATH_MAX:		*val = PATH_MAX; break;
	case _PC_PIPE_BUF:		*val = PIPE_BUF; break;
	case _PC_CHOWN_RESTRICTED:	*val = 1; break;
	case _PC_NO_TRUNC:		*val = 1; break;
	case _PC_VDISABLE:		*val = 0; break;
	case _PC_2_SYMLINKS:		*val = -1; break;
	case _PC_ALLOC_SIZE_MIN:	*val = PAGE_SIZE; break;
	case _PC_ASYNC_IO:		*val = -1; break;
	case _PC_FILESIZEBITS:		*val = 63; break;
	case _PC_PRIO_IO:		*val = -1; break;
	case _PC_REC_INCR_XFER_SIZE:	*val = PAGE_SIZE; break;
	case _PC_REC_MAX_XFER_SIZE:	*val = MAXBSIZE; break;
	case _PC_REC_MIN_XFER_SIZE:	*val = 1; break;
	case _PC_REC_XFER_ALIGN:	*val = PAGE_SIZE; break;
	case _PC_SYMLINK_MAX:		*val = SYMLINK_MAX; break;
	case _PC_SYNC_IO:		*val = -1; break;
	case _PC_TIMESTAMP_RESOLUTION:	*val = 1; break;
	default:			return EINVAL;
	}
	return 0;
}

static int
do_pathconf(struct proc *p, int dirfd, const char *upath, int name,
    register_t *retval)
{
	char *path = malloc(MAXPATHLEN, M_TEMP, M_WAITOK);
	struct nameidata nd;
	long val;
	int err;

	if ((err = copyinstr(upath, path, MAXPATHLEN, NULL)) != 0)
		goto out;
	ndinit(&nd, LOOKUP, FOLLOW, p, dirfd, path);
	if ((err = namei(&nd)) != 0)
		goto out;
	nddone(&nd);
	/* the limits are FS-independent here; existence is what counts */
	if ((err = pathconf_value(name, &val)) != 0)
		goto out;
	retval[0] = val;
out:
	free(path, M_TEMP, MAXPATHLEN);
	return err;
}

int
sys_pathconfat(SYSARGS)
{
	return do_pathconf(p, (int)args[0], (void *)args[1], (int)args[2],
	    retval);
}

int
sys_pathconf(SYSARGS)
{
	return do_pathconf(p, AT_FDCWD, (void *)args[0], (int)args[1],
	    retval);
}

int
sys_fpathconf(SYSARGS)
{
	struct file *fp = fd_getfile(p->p_fd, (int)args[0]);
	long val;
	int err;

	if (fp == NULL)
		return EBADF;
	if ((err = pathconf_value((int)args[1], &val)) != 0)
		return err;
	retval[0] = val;
	return 0;
}

/* ---- waitid ---- */

static void
fill_sigchld(siginfo_t *si, struct process *pr, int code, int status)
{
	memset(si, 0, sizeof(*si));
	si->si_signo = SIGCHLD;
	si->si_errno = 0;
	si->si_code = code;
	si->si_pid = pr->ps_pid;
	si->si_uid = pr->ps_ucred ? pr->ps_ucred->cr_ruid : 0;
	si->si_status = status;
	si->si_utime = pr->ps_uticks;
	si->si_stime = pr->ps_sticks;
}

int
sys_waitid(SYSARGS)
{
	idtype_t type = (idtype_t)args[0];
	id_t id = (id_t)args[1];
	siginfo_t *usi = (siginfo_t *)args[2];
	int options = (int)args[3];
	struct process *qr = p->p_p, *pr;
	siginfo_t si;
	int nfound, err;

	if (type < P_ALL || type > P_PID)
		return EINVAL;
	if (options & ~(WEXITED | WSTOPPED | WCONTINUED | WNOHANG |
	    WNOWAIT | WTRAPPED))
		return EINVAL;
	if (!(options & (WEXITED | WSTOPPED | WCONTINUED)))
		return EINVAL;

	/*
	 * Under proctree_mtx: the children, their flags and a zombie's
	 * remains.  The siginfo is made under it and copied out after.
	 */
	PROCTREE_LOCK();
	for (;;) {
		nfound = 0;
		LIST_FOREACH(pr, &qr->ps_children, ps_sibling) {
			int want;

			switch (type) {
			case P_ALL:
				break;
			case P_PID:
				if (pr->ps_pid != id)
					continue;
				break;
			case P_PGID:
				if (pr->ps_pgrp == NULL ||
				    pr->ps_pgrp->pg_id != id)
					continue;
				break;
			}
			nfound++;
			if ((pr->ps_flags & PS_ZOMBIE) &&
			    (options & WEXITED)) {
				if (WIFSIGNALED(pr->ps_xstat))
					fill_sigchld(&si, pr, CLD_KILLED,
					    WTERMSIG(pr->ps_xstat));
				else
					fill_sigchld(&si, pr, CLD_EXITED,
					    WEXITSTATUS(pr->ps_xstat));
				if (options & WNOWAIT) {
					PROCTREE_UNLOCK();
					return copyout(&si, usi, sizeof(si));
				}
				qr->ps_cuticks += pr->ps_uticks + pr->ps_cuticks;
				qr->ps_csticks += pr->ps_sticks + pr->ps_csticks;
				process_zap_unlink(pr);
				PROCTREE_UNLOCK();
				process_zap_free(pr);
				return copyout(&si, usi, sizeof(si));
			}
			if ((pr->ps_flags & PS_STOPPED) &&
			    !(pr->ps_flags & PS_WAITED)) {
				int traced = (pr->ps_flags & PS_TRACED) != 0;

				want = traced ? (options & WTRAPPED) :
				    (options & WSTOPPED);
				if (!want)
					continue;
				if (!(options & WNOWAIT))
					PSFLAG_SET(pr, PS_WAITED);
				fill_sigchld(&si, pr,
				    traced ? CLD_TRAPPED : CLD_STOPPED,
				    WSTOPSIG(pr->ps_xstat));
				PROCTREE_UNLOCK();
				return copyout(&si, usi, sizeof(si));
			}
			if ((options & WCONTINUED) &&
			    (pr->ps_flags & PS_CONTINUED)) {
				if (!(options & WNOWAIT))
					PSFLAG_CLR(pr, PS_CONTINUED);
				fill_sigchld(&si, pr, CLD_CONTINUED, 0);
				PROCTREE_UNLOCK();
				return copyout(&si, usi, sizeof(si));
			}
		}
		if (nfound == 0) {
			PROCTREE_UNLOCK();
			return ECHILD;
		}
		if (options & WNOHANG) {
			PROCTREE_UNLOCK();
			memset(&si, 0, sizeof(si));
			return copyout(&si, usi, sizeof(si));
		}
		if ((err = msleep(qr, &proctree_mtx, PCATCH, "waitid", 0)) != 0) {
			PROCTREE_UNLOCK();
			return err;
		}
	}
}
