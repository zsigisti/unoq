/*
 * Processes.  One thread per process (OpenBSD's proc/process split is
 * folded together until threads are needed).
 */
#ifndef _SYS_PROC_H_
#define _SYS_PROC_H_
#include <sys/param.h>
#include <sys/queue.h>
#include <sys/signal.h>
#include <sys/resource.h>
#include <sys/time.h>
#include <machine/frame.h>
#include <machine/pcb.h>

struct vmspace;
struct filedesc;
struct vnode;
struct tty;

struct ucred {
	int	cr_ref;
	uid_t	cr_uid, cr_ruid, cr_svuid;
	gid_t	cr_gid, cr_rgid, cr_svgid;
	int	cr_ngroups;
	gid_t	cr_groups[16];
};

struct session {
	int		s_count;
	pid_t		s_sid;
	struct proc	*s_leader;
	struct tty	*s_ttyp;
	struct vnode	*s_ttyvp;
	char		s_login[32];
};

struct pgrp {
	LIST_ENTRY(pgrp)	pg_hash;
	LIST_HEAD(, proc)	pg_members;
	struct session		*pg_session;
	pid_t			pg_id;
	int			pg_jobc;
};

struct sigacts {
	struct sigaction	ps_sigact[NSIG];
	sigset_t		ps_sigonstack;
	sigset_t		ps_siginfo;
	sigset_t		ps_sigreset;
	sigset_t		ps_signodefer;
	sigset_t		ps_sigcatch;
	sigset_t		ps_sigignore;
	int			ps_flags;
#define SAS_NOCLDSTOP	0x01
#define SAS_NOCLDWAIT	0x02
};

enum pstat { SIDL = 1, SRUN, SSLEEP, SSTOP, SZOMB, SDEAD, SONPROC };

struct proc {
	TAILQ_ENTRY(proc)	p_runq;		/* run or sleep queue */
	LIST_ENTRY(proc)	p_list;		/* allproc / zombproc */
	LIST_ENTRY(proc)	p_hash;		/* pid hash */
	LIST_ENTRY(proc)	p_sibling;
	LIST_HEAD(, proc)	p_children;
	LIST_ENTRY(proc)	p_pglist;
	struct proc		*p_pptr;
	struct pgrp		*p_pgrp;

	pid_t			p_pid;
	volatile enum pstat	p_stat;
	int			p_flag;
	int			p_cpu;		/* last cpu */
	const volatile void	*p_wchan;
	const char		*p_wmesg;
	uint64_t		p_sleepend;	/* tick deadline, 0 none */
	int			p_slptimeo;	/* set when timed out */
	int			p_slice;	/* ticks left in quantum */
	int			p_nice;

	struct pcb		p_pcb;
	vaddr_t			p_kstack;	/* base of kernel stack */
	struct trapframe	*p_tf;		/* user frame (top of kstack) */
	vaddr_t			p_onfault;	/* copyin/out recovery */

	struct vmspace		*p_vmspace;
	struct filedesc		*p_fd;
	struct vnode		*p_cwd, *p_root;
	struct ucred		*p_ucred;
	mode_t			p_umask;

	sigset_t		p_siglist;
	sigset_t		p_sigmask;
	sigset_t		p_oldmask;	/* sigsuspend */
	struct sigacts		*p_sigacts;
	stack_t			p_sigstk;
	siginfo_t		p_si[NSIG];	/* pending info */
	int			p_xstat;	/* exit status / stop sig */
	int			p_ptracesig;

	struct rlimit		p_rlimit[RLIM_NLIMITS];
	struct itimerval	p_itimer;	/* ITIMER_REAL */
	uint64_t		p_alarm_tick;
	uint64_t		p_uticks, p_sticks;
	uint64_t		p_cuticks, p_csticks;	/* reaped children */
	struct timespec		p_start;
	char			p_comm[MAXCOMLEN + 1];
	vaddr_t			p_sigcode;	/* trampoline in user VA */
	uint64_t		p_tcb;		/* tpidr_el0 */
	struct vnode		*p_textvp;
	char			p_execpath[64];
	char			p_args[512];	/* argv strings, NUL-separated */
	int			p_argslen;
	int			p_argc;
};

/* p_flag */
#define P_SYSTEM	0x0001		/* kernel thread */
#define P_CONTROLT	0x0002		/* has a controlling tty */
#define P_PPWAIT	0x0004		/* vfork parent waiting */
#define P_WEXIT		0x0008		/* exiting */
#define P_EXEC		0x0010		/* did exec */
#define P_SUGID		0x0020
#define P_WAITED	0x0040		/* stop reported to parent */
#define P_SINTR		0x0080		/* sleep is interruptible */
#define P_TRACED	0x0100
#define P_CONTINUED	0x0200
#define P_SIGSUSPEND	0x0400
#define P_INEXEC	0x0800

/* sleep priorities (OpenBSD values; unoq does not use them to schedule) */
#define PSWP	0
#define PVM	4
#define PINOD	8
#define PRIBIO	16
#define PVFS	20
#define PZERO	22
#define PSOCK	24
#define PWAIT	32
#define PLOCK	36
#define PPAUSE	40
#define PUSER	50
/* tsleep priority flags */
#define PCATCH		0x100
#define PNORELOCK	0x200

#define PID_MAX		99999
#define NO_PID		(PID_MAX + 1)

extern LIST_HEAD(proclist, proc) allproc, zombproc;
extern struct proc proc0;
extern struct proc *initproc;
extern struct spinlock sched_lock;
extern int nprocs;

/* kern_proc.c */
struct proc	*pfind(pid_t);
struct pgrp	*pgfind(pid_t);
struct proc	*proc_alloc(void);
void		 proc_free(struct proc *);
pid_t		 pid_alloc(void);
int		 enterpgrp(struct proc *, pid_t, int mksess);
void		 leavepgrp(struct proc *);
void		 proc_init(void);
void		 pgsignal(struct pgrp *, int sig, int checkctty);
void		 fixjobc(struct proc *, struct pgrp *, int);
struct ucred	*crget(void);
struct ucred	*crdup(struct ucred *);
void		 crfree(struct ucred *);
void		 crhold(struct ucred *);
int		 suser(struct proc *);

/* kern_synch.c */
int	 tsleep(const volatile void *, int pri, const char *, int timo);
int	 tsleep_nsec(const volatile void *, int pri, const char *, uint64_t ns);
void	 wakeup(const volatile void *);
void	 wakeup_locked(const volatile void *);	/* sched_lock held */
#define INTR_KEEP	(~0ULL)	/* sleep_interlocked: no mask to restore */
int	 sleep_interlocked(const volatile void *, int, const char *, int,
	    uint64_t (*)(void *), void *);
void	 wakeup_one(const volatile void *);
void	 setrunnable(struct proc *);
void	 sched_add(struct proc *);
void	 mi_switch(void);
void	 yield(void);
void	 sched_init(void);
void	 sched_tick(void);
void	 sched_idle(void) __dead;
void	 need_resched(void);
void	 unsleep(struct proc *);

/* kern_fork.c */
int	 fork1(struct proc *, int flags, struct proc **);
struct proc *kthread_create(void (*)(void *), void *, const char *);
#define FORK_VFORK	0x1

/* kern_exit.c */
void	 exit1(struct proc *, int xstat) __dead;
void	 proc_reap(void);

/* kern_sig.c */
void	 psignal(struct proc *, int);
void	 psignal_info(struct proc *, int, siginfo_t *);
int	 issignal(struct proc *);
void	 postsig(struct proc *, int);
void	 siginit(struct proc *);
void	 execsigs(struct proc *);
void	 sigexit(struct proc *, int) __dead;
int	 cursig(struct proc *);
void	 child_stopped(struct proc *);

/* machine dependent */
void	 cpu_switchto(struct proc *old, struct proc *new);
void	 cpu_fork(struct proc *parent, struct proc *child,
	    void (*func)(void *), void *arg);
void	 cpu_exec_setregs(struct proc *, vaddr_t entry, vaddr_t sp);
void	 sendsig(struct proc *, int sig, sigset_t mask, siginfo_t *);
void	 proc_trampoline(void);
void	 userret(struct trapframe *);

/* giant kernel lock */
void	 KERNEL_LOCK(void);
void	 KERNEL_UNLOCK(void);
int	 KERNEL_LOCKED(void);
int	 kernel_lock_release_all(void);
void	 kernel_lock_reacquire(int);
#endif
