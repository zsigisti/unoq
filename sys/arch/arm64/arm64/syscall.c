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
#include <sys/pledge.h>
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

	/* each subsystem locks for itself (docs/nogiant.md) */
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
	uint64_t promise;
	if ((p->p_p->ps_flags & PS_PLEDGE) &&
	    (err = pledge_syscall(p, (int)MIN(code, 0xffff), &promise)) != 0)
		err = pledge_fail(p, err, promise);
	else if (code < (uint64_t)nsysent) {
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
