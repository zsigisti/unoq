/*
 * svc #0 from EL0.  OpenBSD arm64 convention: x8 = number, x0-x7 =
 * arguments, x0 = result, carry = error, return 8 bytes past the svc
 * (skipping the dsb/isb speculation barrier in libc's stubs).
 */
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/ktrace.h>
#include <sys/glockstat.h>
#include <machine/cpu.h>
#include <machine/frame.h>

typedef int sy_call_t(struct proc *, uint64_t *, register_t *);
extern sy_call_t *const sysent[];
extern const int nsysent;
extern const char *const syscallnames[];
extern const unsigned char sysent_nargs[];
extern sy_call_t *const linux_sysent[];
extern const int linux_nsysent;
extern const char *const linux_syscallnames[];
extern int linux_errno(int);
static int strace_on;

/*
 * Syscalls that run without the giant lock.  Each one touches only
 *  - its own thread (p_tid, p_tcb, p_ucred: only the thread itself
 *    replaces its credential pointer, and the reference it holds keeps
 *    the old one alive),
 *  - process fields fixed for the life of the process (ps_pid) or read
 *    as one word (ps_flags),
 *  - the clock: the counter and boottime_nsec, one atomic word,
 *  - user memory through copyout, whose faults take the giant lock
 *    (trap.c),
 * and never sleeps on a channel (sched_yield only gives up the CPU).
 * Anything that reads another thread's or process's state, or a
 * structure that can change under it, stays locked: getppid (the
 * parent can exit and be freed), getpgrp, sigprocmask (signal posting
 * reads the mask under the lock), nanosleep (signal checks need it).
 *
 * The lock-free path is also skipped while the thread's credentials
 * are stale (refreshcreds needs the lock) or the process is ktraced.
 * Boot option "syscall=giant" sends every syscall through the lock;
 * sysctl kern.1001 (glockstat -n 0|1) switches at run time.  Each
 * syscall decides once at entry, so a switch needs no synchronization.
 */
static const unsigned char sys_nolock[] = {
	[SYS_getpid] = 1,
	[SYS_getthrid] = 1,
	[SYS_getuid] = 1,
	[SYS_geteuid] = 1,
	[SYS_getgid] = 1,
	[SYS_getegid] = 1,
	[SYS_issetugid] = 1,
	[SYS___get_tcb] = 1,
	[SYS___set_tcb] = 1,
	[SYS_clock_gettime] = 1,
	[SYS_clock_getres] = 1,
	[SYS_gettimeofday] = 1,
	[SYS_sched_yield] = 1,
};
int syscall_nolock_on = 1;	/* kern.1001 */

void
syscall_init(void)
{
	const char *m = cmdline_get("syscall");

	if (m != NULL && strcmp(m, "giant") == 0) {
		syscall_nolock_on = 0;
		printf("syscall: every syscall under the giant lock "
		    "(syscall=giant)\n");
	}
}

static inline int
syscall_nolock(struct proc *p, uint64_t code)
{
	return code < nitems(sys_nolock) && sys_nolock[code] &&
	    __atomic_load_n(&syscall_nolock_on, __ATOMIC_RELAXED) &&
	    p->p_ucred == p->p_p->ps_ucred && p->p_p->ps_traceflag == 0;
}

int
sys_nosys(struct proc *p, uint64_t *args, register_t *retval)
{
	return ENOSYS;
}

void
syscall(struct trapframe *tf)
{
	struct proc *p = curproc;
	uint64_t code = tf->tf_x[8], args[8];
	register_t rval[2] = { 0, 0 };
	int err, shift = 0;
	int linux = (p->p_p->ps_flags & PS_LINUX) != 0;

#ifdef SYS___syscall
	if (!linux && code == SYS___syscall) {
		code = tf->tf_x[0];
		shift = 1;
	}
#endif
	for (int i = 0; i < 8 - shift; i++)
		args[i] = tf->tf_x[i + shift];

	p->p_glsite = linux ? P_GLSITE_LINUX : (int)MIN(code, 0x7ffffffe) + 1;
	if (!linux && syscall_nolock(p, code)) {
		/* OpenBSD stub: skip the svc and the dsb (see below) */
		tf->tf_elr += 8;
		glockstat_syscall_unlocked();
		do
			err = sysent[code](p, args, rval);
		while (err == ERELOOKUP);
		p->p_glsite = 0;
		goto out;
	}
	KERNEL_LOCK();
	glockstat_syscall_locked();
	if (p->p_ucred != p->p_p->ps_ucred)
		refreshcreds(p);	/* another thread changed them */
	if (linux) {
		/* Linux ABI: same registers, different table and a
		 * -errno return in x0 instead of the carry flag.  ELR
		 * already points just past the svc, which is where a
		 * Linux stub expects to resume (Linux stubs have no
		 * dsb/isb barrier, unlike the OpenBSD ones below). */
		if (code < (uint64_t)linux_nsysent)
			do
				err = linux_sysent[code](p, args, rval);
			while (err == ERELOOKUP);
		else
			err = ENOSYS;
		if (err == ERESTART)
			err = EINTR;
		/* always worth knowing when porting: the first 64 per boot */
		static int linux_enosys_shown;
		if (err == ENOSYS && (strace_on || linux_enosys_shown++ < 64))
			printf("pid %d (%s): unimplemented linux syscall %s\n",
			    p->p_p->ps_pid, p->p_p->ps_comm,
			    code < (uint64_t)linux_nsysent ?
			    linux_syscallnames[code] : "?");
		KERNEL_UNLOCK();
		p->p_glsite = 0;
		switch (err) {
		case 0:
			tf->tf_x[0] = rval[0];
			tf->tf_spsr &= ~PSR_C;
			break;
		case EJUSTRETURN:
			break;
		default:
			/* handlers return BSD errnos; Linux expects its own
			 * numbering, negated into x0 */
			tf->tf_x[0] = (uint64_t)(-(int64_t)linux_errno(err));
			tf->tf_spsr &= ~PSR_C;
			break;
		}
		return;
	}
	/* OpenBSD stubs are "svc; dsb nsh; isb": skip the svc and the
	 * dsb, landing on the isb */
	tf->tf_elr += 8;
	if (code < (uint64_t)nsysent && KTRPOINT(p, KTR_SYSCALL))
		ktrsyscall(p, code, sysent_nargs[code] * sizeof(register_t),
		    (register_t *)args);
	if (code < (uint64_t)nsysent) {
		do	/* ERELOOKUP: see vfs_vops.c */
			err = sysent[code](p, args, rval);
		while (err == ERELOOKUP);
		if (err == ENOSYS && strace_on)
			printf("pid %d (%s): unimplemented syscall %s\n",
			    p->p_p->ps_pid, p->p_p->ps_comm, syscallnames[code]);
	} else
		err = ENOSYS;
	if (KTRPOINT(p, KTR_SYSRET))
		ktrsysret(p, code, err, rval);
	KERNEL_UNLOCK();
	p->p_glsite = 0;

out:
	switch (err) {
	case 0:
		tf->tf_x[0] = rval[0];
		tf->tf_spsr &= ~PSR_C;
		break;
	case ERESTART:
		tf->tf_elr -= 12;	/* back onto the svc */
		break;
	case EJUSTRETURN:
		break;
	default:
		tf->tf_x[0] = err;
		tf->tf_spsr |= PSR_C;
		break;
	}
}

void
syscall_trace(int on)
{
	strace_on = on;
}
