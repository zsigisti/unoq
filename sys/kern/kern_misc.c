/* Assorted small system calls. */
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/reboot.h>
#include <sys/vnode.h>
#include <uvm/uvm_vnode.h>
#include <machine/cpu.h>
#include <machine/cpufunc.h>

#define SYSARGS	struct proc *p, uint64_t *args, register_t *retval

void	arc4random_buf(void *, size_t);

int
sys___set_tcb(SYSARGS)
{
	uint64_t s = intr_disable();	/* a switch saves the register */

	p->p_tcb = args[0];
	WRITE_SPECIALREG(tpidr_el0, p->p_tcb);
	intr_restore(s);
	return 0;
}

int
sys___get_tcb(SYSARGS)
{
	retval[0] = p->p_tcb;
	return 0;
}

int
sys_getentropy(SYSARGS)
{
	char buf[256];
	size_t n = (size_t)args[1];

	if (n > sizeof(buf))
		return EINVAL;
	arc4random_buf(buf, n);
	return copyout(buf, (void *)args[0], n);
}

int
sys_sendsyslog(SYSARGS)
{
	char buf[256];
	size_t n = MIN((size_t)args[1], sizeof(buf) - 1);
	int err;

	if ((err = copyin((void *)args[0], buf, n)) != 0)
		return err;
	buf[n] = 0;
	printf("syslog: %s%s", buf, (n && buf[n - 1] == '\n') ? "" : "\n");
	return 0;
}

int
sys_sched_yield(SYSARGS)
{
	yield();
	return 0;
}

/* Security hooks that would only restrict: accepted, not enforced yet. */
int sys_pinsyscalls(SYSARGS) { return 0; }
/* utrace(2): kern_ktrace.c */

/*
 * revoke(2): reboot(8) and login use it on terminals before handing them
 * over.  There is one console and no untrusted logins yet, so access is
 * not taken away from other descriptors; only the permission is checked.
 */
int
sys_revoke(SYSARGS)
{
	return suser(p);
}

int
sys_reboot(SYSARGS)
{
	int opt = (int)args[0], err;
	struct mount *mp;

	if ((err = suser(p)) != 0)
		return err;
	if (!(opt & RB_NOSYNC)) {
		/* held for good, as the mount locks below: no more mounts */
		uvn_sync(NULL);		/* mapped files; takes the mount locks */
		srw_enter(&vfs_mountlock);
		TAILQ_FOREACH(mp, &mountlist, mnt_list) {
			/* for good: other threads stay out of it now */
			srw_enter(&mp->mnt_lock);
			curproc->p_fsdepth++;
			if (mp->mnt_shutdown)
				mp->mnt_shutdown(mp);
			else if (mp->mnt_sync)
				mp->mnt_sync(mp);
		}
	}
	printf("\n%s\n", (opt & RB_HALT) ? ((opt & RB_POWERDOWN) ?
	    "powering off" : "halted") : "rebooting");
	if (opt & RB_HALT) {
		if (opt & RB_POWERDOWN)
			cpu_poweroff();
		intr_disable();
		for (;;)
			wfi();
	}
	cpu_reset();
}
