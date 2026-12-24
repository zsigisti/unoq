/* KERN_PROC / KERN_PROC_ARGS for ps(1), top(1), pgrep(1). */
#include <sys/systm.h>
#include <sys/malloc.h>
#include <sys/pledge.h>
#include <sys/proc.h>
#include <sys/tty.h>
#include <sys/conf.h>
#include <sys/sysctl.h>
#include <machine/cpu.h>
#include <uvm/uvm_extern.h>


/* The thread whose state stands for the process: the busiest one. */
static struct proc *
process_rep(struct process *pr)
{
	static const int rank[] = { [SONPROC] = 5, [SRUN] = 4, [SSLEEP] = 3,
	    [SSTOP] = 2, [SIDL] = 1 };
	struct proc *p, *best = NULL;

	TAILQ_FOREACH(p, &pr->ps_threads, p_thr_link)
		if (best == NULL || rank[p->p_stat] > rank[best->p_stat])
			best = p;
	return best ? best : pr->ps_mainproc;
}

/*
 * t: the thread for a per-thread entry, NULL for the process entry.
 * proctree_mtx (group, session, tty, parent) and pr's ps_mtx (threads,
 * credentials, address space) held.
 */
static void
fill_kproc(struct process *pr, struct proc *t, struct kinfo_proc *kp)
{
	struct proc *p = t ? t : process_rep(pr);
	struct session *s = pr->ps_pgrp ? pr->ps_pgrp->pg_session : NULL;
	struct tty *tp = s ? s->s_ttyp : NULL;
	struct ucred *cr = pr->ps_ucred;
	uint64_t ut = t ? t->p_uticks : pr->ps_uticks;
	uint64_t st = t ? t->p_sticks : pr->ps_sticks;

	memset(kp, 0, sizeof(*kp));
	kp->p_paddr = (uint64_t)(uintptr_t)pr;
	kp->p_vmspace = (uint64_t)(uintptr_t)pr->ps_vmspace;
	kp->p_sess = (uint64_t)(uintptr_t)s;
	kp->p_pid = pr->ps_pid;
	kp->p_ppid = pr->ps_pptr ? pr->ps_pptr->ps_pid : 0;
	kp->p_sid = s ? s->s_sid : 0;
	kp->p__pgid = pr->ps_pgrp ? pr->ps_pgrp->pg_id : 0;
	kp->p_tpgid = (tp && tp->t_pgrp) ? tp->t_pgrp->pg_id : -1;
	kp->p_tdev = tp ? tp->t_dev : (dev_t)-1;	/* wave1-ipc */
	if (pr->ps_flags & PS_CONTROLT)
		kp->p_eflag |= EPROC_CTTY;
	if (s && s->s_leader == pr)
		kp->p_eflag |= EPROC_SLEADER;
	kp->p_pledge = pr->ps_pledge & PLEDGE_USERSET;
	if (pr->ps_nunveil != 0)
		kp->p_eflag |= EPROC_UNVEIL;
	if (pr->ps_uvdone || ((pr->ps_flags & PS_PLEDGE) &&
	    (pr->ps_pledge & PLEDGE_UNVEIL) == 0))
		kp->p_eflag |= EPROC_LKUNVEIL;
	if (cr) {
		kp->p_uid = cr->cr_uid;
		kp->p_ruid = cr->cr_ruid;
		kp->p_gid = cr->cr_gid;
		kp->p_rgid = cr->cr_rgid;
		kp->p_ngroups = MIN(cr->cr_ngroups, KI_NGROUPS);
		for (int i = 0; i < kp->p_ngroups; i++)
			kp->p_groups[i] = cr->cr_groups[i];
	}
	kp->p_jobc = pr->ps_pgrp ? (int16_t)pr->ps_pgrp->pg_jobc : 0;
	kp->p_psflags = pr->ps_flags;
	kp->p_flag = p ? p->p_flag : 0;
	kp->p_nice = NZERO + pr->ps_nice;
	kp->p_rtableid = pr->ps_rtableid;
	kp->p_priority = kp->p_usrpri = 50;
	if (p) {
		kp->p_usrpri = p->p_usrpri;
		kp->p_priority = p->p_stat == SSLEEP ? 24 : p->p_priority;
		kp->p_estcpu = p->p_estcpu;
		kp->p_cpticks = p->p_cpticks;
		kp->p_pctcpu = p->p_pctcpu;
	}
	kp->p_xstat = (uint16_t)pr->ps_xstat;
	kp->p_siglist = pr->ps_siglist | (p ? p->p_siglist : 0);
	if (p) {
		kp->p_stat = (int8_t)p->p_stat;
		kp->p_sigmask = p->p_sigmask;
		if (p->p_wmesg && p->p_stat == SSLEEP)
			strlcpy(kp->p_wmesg, p->p_wmesg, sizeof(kp->p_wmesg));
		kp->p_wchan = (uint64_t)(uintptr_t)p->p_wchan;
		kp->p_cpuid = p->p_stat == SONPROC ? p->p_cpu : KI_NOCPU;
	} else {
		kp->p_stat = SDEAD;
		kp->p_cpuid = KI_NOCPU;
	}
	if (t) {
		kp->p_tid = t->p_tid;
		strlcpy(kp->p_name, t->p_name, sizeof(kp->p_name));
	} else
		kp->p_tid = -1;
	if (pr->ps_sigacts) {
		kp->p_sigignore = pr->ps_sigacts->ps_sigignore;
		kp->p_sigcatch = pr->ps_sigacts->ps_sigcatch;
	}
	strlcpy(kp->p_comm, pr->ps_comm, sizeof(kp->p_comm));
	if (s)
		strlcpy(kp->p_login, s->s_login, sizeof(kp->p_login));
	if (pr->ps_vmspace) {
		kp->p_vm_rssize = pr->ps_vmspace->vm_pmap->pm_resident;
		kp->p_vm_dsize = atop(pr->ps_vmspace->vm_dend -
		    pr->ps_vmspace->vm_daddr);
		kp->p_vm_ssize = atop(MAXSSIZ);
	}
	kp->p_rlim_rss_cur = pr->ps_rlimit[RLIMIT_RSS].rlim_cur;
	kp->p_uticks = ut;
	kp->p_sticks = st;
	kp->p_rtime_sec = (ut + st) / hz;
	kp->p_rtime_usec = ((ut + st) % hz) * (1000000 / hz);
	kp->p_uvalid = 1;
	kp->p_ustart_sec = nsecboottime() / 1000000000LL + pr->ps_start.tv_sec;
	kp->p_uutime_sec = ut / hz;
	kp->p_uutime_usec = (ut % hz) * (1000000 / hz);
	kp->p_ustime_sec = st / hz;
	kp->p_ustime_usec = (st % hz) * (1000000 / hz);
	kp->p_uru_maxrss = kp->p_vm_rssize * (PAGE_SIZE / 1024);
}

static int
match(struct process *pr, int op, int arg)
{
	struct session *s = pr->ps_pgrp ? pr->ps_pgrp->pg_session : NULL;

	switch (op) {
	case KERN_PROC_ALL:
		return !(pr->ps_flags & PS_SYSTEM);
	case KERN_PROC_KTHREAD:
		return 1;
	case KERN_PROC_PID:
		return pr->ps_pid == arg;
	case KERN_PROC_PGRP:
		return pr->ps_pgrp && pr->ps_pgrp->pg_id == arg;
	case KERN_PROC_SESSION:
		return s && s->s_sid == arg;
	case KERN_PROC_TTY:
		return s && s->s_ttyp && arg == (int)s->s_ttyp->t_dev;
	case KERN_PROC_UID:
		return pr->ps_ucred && pr->ps_ucred->cr_uid == (uid_t)arg;
	case KERN_PROC_RUID:
		return pr->ps_ucred && pr->ps_ucred->cr_ruid == (uid_t)arg;
	}
	return 0;
}

/*
 * mib: KERN_PROC, op, arg, elemsize, elemcount.  With
 * KERN_PROC_SHOW_THREADS each process entry (p_tid -1) is followed by
 * one entry per thread, as on OpenBSD.
 */
int
sysctl_kern_proc(int *mib, u_int len, void *uold, size_t *oldlen)
{
	size_t esize, want, n = 0, room;
	struct process *pr;
	struct proc *t;
	char *buf = NULL;
	int err = 0, op, dothreads;

	if (len != 5)
		return EINVAL;
	op = mib[1] & ~KERN_PROC_SHOW_THREADS;
	dothreads = (mib[1] & KERN_PROC_SHOW_THREADS) != 0;
	esize = (size_t)mib[3];
	want = (size_t)mib[4];
	if (esize == 0 || esize > sizeof(struct kinfo_proc))
		return EINVAL;
	room = uold ? MIN(*oldlen / esize, want) : 0;
	/*
	 * Entries are made under the locks into a kernel buffer and copied
	 * out at the end: the list can't be walked across a copyout (it may
	 * sleep, and processes come and go meanwhile).
	 */
	room = MIN(room, 16384);
	if (room)
		buf = malloc(room * sizeof(struct kinfo_proc), M_TEMP, M_WAITOK);
	PROCTREE_LOCK();
	LIST_FOREACH(pr, &allprocess, ps_list) {
		mtx_enter(&pr->ps_mtx);
		if (TAILQ_EMPTY(&pr->ps_threads) || !match(pr, op, mib[2])) {
			mtx_leave(&pr->ps_mtx);
			continue;
		}
		t = NULL;
		do {
			if (n < room)
				fill_kproc(pr, t, (struct kinfo_proc *)buf + n);
			n++;
			t = t ? TAILQ_NEXT(t, p_thr_link) :
			    TAILQ_FIRST(&pr->ps_threads);
		} while (dothreads && t != NULL);
		mtx_leave(&pr->ps_mtx);
	}
	PROCTREE_UNLOCK();
	if (uold == NULL) {
		*oldlen = (n + 10) * esize;	/* room to grow, as OpenBSD */
		return 0;
	}
	for (size_t i = 0; i < MIN(n, room) && err == 0; i++)
		err = copyout((struct kinfo_proc *)buf + i,
		    (char *)uold + i * esize, esize);
	if (buf)
		free(buf, M_TEMP, room * sizeof(struct kinfo_proc));
	if (err)
		return err;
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
	struct process *p;
	size_t need, ptrs;
	char *buf;
	int err;

	char args[sizeof(p->ps_args)];
	int argc, argslen;

	if (len != 3)
		return EINVAL;
	PROCTREE_LOCK();
	if ((p = prfind(mib[1])) == NULL) {
		PROCTREE_UNLOCK();
		return ESRCH;
	}
	mtx_enter(&p->ps_mtx);		/* exec rewrites them */
	argc = p->ps_argc;
	argslen = p->ps_argslen;
	memcpy(args, p->ps_args, argslen);
	mtx_leave(&p->ps_mtx);
	PROCTREE_UNLOCK();
	if (mib[2] != KERN_PROC_ARGV) {
		*oldlen = 0;		/* no environment kept */
		return 0;
	}
	ptrs = (argc + 1) * sizeof(char *);
	need = ptrs + argslen;
	if (uold == NULL) {
		*oldlen = need;
		return 0;
	}
	if (*oldlen < need)
		return ENOMEM;
	buf = malloc(need, M_TEMP, M_WAITOK);
	char **v = (char **)buf, *q = buf + ptrs;
	memcpy(q, args, argslen);
	for (int i = 0; i < argc; i++) {
		v[i] = (char *)uold + (q - buf);
		q += strlen(q) + 1;
	}
	v[argc] = NULL;
	err = copyout(buf, uold, need);
	free(buf, M_TEMP, need);
	*oldlen = need;
	return err;
}
