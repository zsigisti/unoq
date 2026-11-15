/* KERN_PROC / KERN_PROC_ARGS for ps(1), top(1), pgrep(1). */
#include <sys/systm.h>
#include <sys/malloc.h>
#include <sys/proc.h>
#include <sys/tty.h>
#include <sys/conf.h>
#include <sys/sysctl.h>
#include <machine/cpu.h>
#include <uvm/uvm_extern.h>

/* OpenBSD process flags as ps(1) expects them */
#define PS_CONTROLT	0x00000001
#define PS_SYSTEM	0x00010000

extern struct timespec boottime_ts;

static void
fill_kproc(struct proc *p, struct kinfo_proc *kp)
{
	struct session *s = p->p_pgrp ? p->p_pgrp->pg_session : NULL;
	struct tty *tp = s ? s->s_ttyp : NULL;
	uint64_t ut = p->p_uticks, st = p->p_sticks;

	memset(kp, 0, sizeof(*kp));
	kp->p_paddr = (uint64_t)(uintptr_t)p;
	kp->p_vmspace = (uint64_t)(uintptr_t)p->p_vmspace;
	kp->p_sess = (uint64_t)(uintptr_t)s;
	kp->p_pid = p->p_pid;
	kp->p_ppid = p->p_pptr ? p->p_pptr->p_pid : 0;
	kp->p_sid = s ? s->s_sid : 0;
	kp->p__pgid = p->p_pgrp ? p->p_pgrp->pg_id : 0;
	kp->p_tpgid = (tp && tp->t_pgrp) ? tp->t_pgrp->pg_id : -1;
	kp->p_tdev = tp ? makedev(CDEV_CONS, 0) : (dev_t)-1;
	if (p->p_flag & P_CONTROLT)
		kp->p_eflag |= EPROC_CTTY;
	if (s && s->s_leader == p)
		kp->p_eflag |= EPROC_SLEADER;
	if (p->p_ucred) {
		kp->p_uid = p->p_ucred->cr_uid;
		kp->p_ruid = p->p_ucred->cr_ruid;
		kp->p_gid = p->p_ucred->cr_gid;
		kp->p_rgid = p->p_ucred->cr_rgid;
		kp->p_ngroups = MIN(p->p_ucred->cr_ngroups, KI_NGROUPS);
		for (int i = 0; i < kp->p_ngroups; i++)
			kp->p_groups[i] = p->p_ucred->cr_groups[i];
	}
	kp->p_jobc = p->p_pgrp ? (int16_t)p->p_pgrp->pg_jobc : 0;
	kp->p_stat = p->p_stat == SONPROC ? SONPROC : (int8_t)p->p_stat;
	kp->p_psflags = (p->p_flag & P_SYSTEM) ? PS_SYSTEM : 0;
	if (p->p_flag & P_CONTROLT)
		kp->p_psflags |= PS_CONTROLT;
	kp->p_flag = kp->p_psflags;
	if (p->p_flag & P_SINTR)
		kp->p_flag |= 0x00000080;	/* OpenBSD P_SINTR */
	kp->p_nice = NZERO + p->p_nice;
	kp->p_priority = kp->p_usrpri = 50;
	kp->p_xstat = (uint16_t)p->p_xstat;
	kp->p_siglist = p->p_siglist;
	kp->p_sigmask = p->p_sigmask;
	if (p->p_sigacts) {
		kp->p_sigignore = p->p_sigacts->ps_sigignore;
		kp->p_sigcatch = p->p_sigacts->ps_sigcatch;
	}
	strlcpy(kp->p_comm, p->p_comm, sizeof(kp->p_comm));
	if (p->p_wmesg && p->p_stat == SSLEEP)
		strlcpy(kp->p_wmesg, p->p_wmesg, sizeof(kp->p_wmesg));
	kp->p_wchan = (uint64_t)(uintptr_t)p->p_wchan;
	if (s)
		strlcpy(kp->p_login, s->s_login, sizeof(kp->p_login));
	if (p->p_vmspace) {
		kp->p_vm_rssize = p->p_vmspace->vm_pmap->pm_resident;
		kp->p_vm_dsize = atop(p->p_vmspace->vm_dend -
		    p->p_vmspace->vm_daddr);
		kp->p_vm_ssize = atop(MAXSSIZ);
	}
	kp->p_rlim_rss_cur = p->p_rlimit[RLIMIT_RSS].rlim_cur;
	kp->p_uticks = ut;
	kp->p_sticks = st;
	kp->p_rtime_sec = (ut + st) / hz;
	kp->p_rtime_usec = ((ut + st) % hz) * (1000000 / hz);
	kp->p_uvalid = 1;
	kp->p_ustart_sec = boottime_ts.tv_sec + p->p_start.tv_sec;
	kp->p_uutime_sec = ut / hz;
	kp->p_uutime_usec = (ut % hz) * (1000000 / hz);
	kp->p_ustime_sec = st / hz;
	kp->p_ustime_usec = (st % hz) * (1000000 / hz);
	kp->p_uru_maxrss = kp->p_vm_rssize * (PAGE_SIZE / 1024);
	kp->p_cpuid = KI_NOCPU;
}

static int
match(struct proc *p, int op, int arg)
{
	struct session *s = p->p_pgrp ? p->p_pgrp->pg_session : NULL;

	switch (op & ~KERN_PROC_SHOW_THREADS) {
	case KERN_PROC_ALL:
		return !(p->p_flag & P_SYSTEM);
	case KERN_PROC_KTHREAD:
		return 1;
	case KERN_PROC_PID:
		return p->p_pid == arg;
	case KERN_PROC_PGRP:
		return p->p_pgrp && p->p_pgrp->pg_id == arg;
	case KERN_PROC_SESSION:
		return s && s->s_sid == arg;
	case KERN_PROC_TTY:
		return s && s->s_ttyp && arg == (int)makedev(CDEV_CONS, 0);
	case KERN_PROC_UID:
		return p->p_ucred && p->p_ucred->cr_uid == (uid_t)arg;
	case KERN_PROC_RUID:
		return p->p_ucred && p->p_ucred->cr_ruid == (uid_t)arg;
	}
	return 0;
}

/* mib: KERN_PROC, op, arg, elemsize, elemcount */
int
sysctl_kern_proc(int *mib, u_int len, void *uold, size_t *oldlen)
{
	size_t esize, want, n = 0, room;
	struct proc *p;
	struct kinfo_proc kp;
	int err = 0;

	if (len != 5)
		return EINVAL;
	esize = (size_t)mib[3];
	want = (size_t)mib[4];
	if (esize == 0 || esize > sizeof(kp))
		return EINVAL;
	room = uold ? MIN(*oldlen / esize, want) : 0;
	LIST_FOREACH(p, &allproc, p_list) {
		if (p->p_stat == SIDL || !match(p, mib[1], mib[2]))
			continue;
		if (uold && n < room) {
			fill_kproc(p, &kp);
			if ((err = copyout(&kp, (char *)uold + n * esize, esize)))
				return err;
		}
		n++;
	}
	if (uold == NULL) {
		*oldlen = (n + 10) * esize;	/* room to grow, as OpenBSD */
		return 0;
	}
	*oldlen = MIN(n, room) * esize;
	return (n > room && room < want) ? ENOMEM : 0;
}

/*
 * mib: KERN_PROC_ARGS, pid, KERN_PROC_ARGV.  Output: argv pointer array
 * (NULL-terminated, pointing into the caller's buffer) then the strings.
 */
int
sysctl_proc_args(int *mib, u_int len, void *uold, size_t *oldlen)
{
	struct proc *p;
	size_t need, ptrs;
	char *buf;
	int err;

	if (len != 3)
		return EINVAL;
	if ((p = pfind(mib[1])) == NULL)
		return ESRCH;
	if (mib[2] != KERN_PROC_ARGV) {
		*oldlen = 0;		/* no environment kept */
		return 0;
	}
	ptrs = (p->p_argc + 1) * sizeof(char *);
	need = ptrs + p->p_argslen;
	if (uold == NULL) {
		*oldlen = need;
		return 0;
	}
	if (*oldlen < need)
		return ENOMEM;
	buf = malloc(need, M_TEMP, M_WAITOK);
	char **v = (char **)buf, *q = buf + ptrs;
	memcpy(q, p->p_args, p->p_argslen);
	for (int i = 0; i < p->p_argc; i++) {
		v[i] = (char *)uold + (q - buf);
		q += strlen(q) + 1;
	}
	v[p->p_argc] = NULL;
	err = copyout(buf, uold, need);
	free(buf, M_TEMP, need);
	*oldlen = need;
	return err;
}
