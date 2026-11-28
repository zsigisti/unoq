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
#include <machine/cpu.h>
#include <machine/frame.h>

typedef int sy_call_t(struct proc *, uint64_t *, register_t *);
extern sy_call_t *const sysent[];
extern const int nsysent;
extern const char *const syscallnames[];
extern const unsigned char sysent_nargs[];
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

	tf->tf_elr += 8;
#ifdef SYS___syscall
	if (code == SYS___syscall) {
		code = tf->tf_x[0];
		shift = 1;
	}
#endif
	for (int i = 0; i < 8 - shift; i++)
		args[i] = tf->tf_x[i + shift];

	KERNEL_LOCK();
	if (p->p_ucred != p->p_p->ps_ucred)
		refreshcreds(p);	/* another thread changed them */
	if (code < (uint64_t)nsysent && KTRPOINT(p, KTR_SYSCALL))
		ktrsyscall(p, code, sysent_nargs[code] * sizeof(register_t),
		    (register_t *)args);
	if (code < (uint64_t)nsysent) {
		err = sysent[code](p, args, rval);
		if (err == ENOSYS && strace_on)
			printf("pid %d (%s): unimplemented syscall %s\n",
			    p->p_p->ps_pid, p->p_p->ps_comm, syscallnames[code]);
	} else
		err = ENOSYS;
	if (KTRPOINT(p, KTR_SYSRET))
		ktrsysret(p, code, err, rval);
	KERNEL_UNLOCK();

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
