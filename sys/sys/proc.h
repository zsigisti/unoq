/*
 * Processes and threads, after OpenBSD: a struct process owns what all
 * its threads share (pid, address space, files, credentials, signal
 * actions, job control, limits, exit status); a struct proc is one
 * thread (kernel stack, registers, TCB, signal mask, sleep state).
 * p->p_p is the thread's process.
 */
#ifndef _SYS_PROC_H_
#define _SYS_PROC_H_
#include <sys/param.h>
#include <sys/queue.h>
#include <sys/signal.h>
#include <sys/resource.h>
#include <sys/time.h>
#include <sys/mutex.h>
#include <sys/sigio.h>
#include <sys/event.h>
#include <machine/frame.h>
#include <machine/pcb.h>

struct vmspace;
struct filedesc;
struct vnode;
struct tty;
struct process;
struct srwlock;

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
	struct process	*s_leader;
	struct tty	*s_ttyp;
	struct vnode	*s_ttyvp;
	char		s_login[32];
};

struct pgrp {
	LIST_ENTRY(pgrp)	pg_hash;
	LIST_HEAD(, process)	pg_members;
	struct session		*pg_session;
	pid_t			pg_id;
	int			pg_jobc;
	struct sigiolst		pg_sigiolist;	/* SIGIO registrations */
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

TAILQ_HEAD(threadlist, proc);

/* What getrusage(2) and ps(1) count besides time. */
struct rucnt {
	uint64_t	nvcsw;		/* gave up the CPU to wait */
	uint64_t	nivcsw;		/* had to give it up */
	uint64_t	nflt;		/* page faults */
};

/* What a process used itself, read once: its last thread may still count. */
struct ownusage {
	uint64_t	uticks, sticks;
	struct rucnt	ru;
};

struct process {
	struct proc		*ps_mainproc;	/* first thread; exits last */
	struct ucred		*ps_ucred;	/* threads cache it in p_ucred */
	LIST_ENTRY(process)	ps_list;	/* allprocess / zombprocess */
	LIST_ENTRY(process)	ps_sibling;
	LIST_HEAD(, process)	ps_children;
	LIST_ENTRY(process)	ps_pglist;
	struct process		*ps_pptr;
	struct pgrp		*ps_pgrp;

	struct threadlist	ps_threads;	/* live threads */
	u_int			ps_threadcnt;	/* entries on ps_threads */
	struct proc		*ps_single;	/* thread single-threading us */

	pid_t			ps_pid;
	int			ps_flags;	/* PS_* */
	struct vmspace		*ps_vmspace;
	struct filedesc		*ps_fd;
	struct vnode		*ps_cwd, *ps_root;
	struct vnode		*ps_textvp;
	mode_t			ps_umask;

	struct sigacts		*ps_sigacts;
	sigset_t		ps_siglist;	/* pending, every thread blocks it */
	siginfo_t		ps_si[NSIG];	/* info for ps_siglist */
	int			ps_xstat;	/* exit status / stop signal */

	struct rlimit		ps_rlimit[RLIM_NLIMITS];
	struct itimerval	ps_itimer;	/* ITIMER_REAL */
	uint64_t		ps_alarm_tick;
	uint64_t		ps_uticks, ps_sticks;	/* all threads ever */
	uint64_t		ps_cuticks, ps_csticks;	/* reaped children */
	struct rucnt		ps_ru, ps_cru;		/* the same two */
	struct timespec		ps_start;
	int			ps_nice;
	char			ps_comm[MAXCOMLEN + 1];
	vaddr_t			ps_sigcode;	/* trampoline in user VA */
	char			ps_execpath[64];
	char			ps_args[512];	/* argv strings, NUL-separated */
	int			ps_argslen;
	int			ps_argc;

	/*
	 * Per-process state of other subsystems goes below, in blocks
	 * marked with the subsystem; it is zeroed by process_alloc and is
	 * not copied on fork unless fork1() is taught to.
	 */

	/* wave1-net: per-process network state */
	u_int			ps_rtableid;	/* setrtable(2) */
	struct sigiolst		ps_sigio;	/* SIGIO registrations */

	/*
	 * ps_mtx: ps_flags, ps_siglist/ps_si, every thread's p_siglist/p_si,
	 * p_sigmask as others read it, ps_threads/ps_threadcnt, ps_single,
	 * ps_xstat, the sigacts, and the EVFILT_PROC klist.  Order:
	 * proctree_mtx -> ps_mtx -> sched_lock.
	 */
	struct mutex		ps_mtx;
	u_int			ps_holdcnt;	/* process_hold: wait4 frees at 0 */
	struct klist		ps_klist;
	int			ps_xexit;	/* exit code */
	int			ps_xsig;	/* fatal signal */

	/* ktrace (kern_ktrace.c) */
	int			ps_traceflag;	/* KTRFAC_* */
	struct vnode		*ps_tracevp;	/* trace file */
	struct ucred		*ps_tracecred;	/* its writer's credentials */

	/* ptrace (sys_process.c) */
	struct process		*ps_opptr;	/* parent before PT_ATTACH */
	int			ps_ptsig;	/* signal the tracer passes on */

	/* kbind(2): ld.so's lazy binding (sys_process.c) */
	u_long			ps_kbind_addr;	/* the one PC allowed to call it */
#define	BOGO_PC		((u_long)-1)	/* or nobody any more */
	uint64_t		ps_kbind_cookie;

	/* pledge(2), unveil(2): kern_pledge.c, kern_unveil.c; ps_mtx */
	uint64_t		ps_pledge;	/* promises, with PS_PLEDGE */
	uint64_t		ps_execpledge;	/* the next program's */
	struct unveil		*ps_unveil;	/* what it sees; NULL: all */
	u_int			ps_nunveil;
	int			ps_uvdone;	/* unveil(NULL, NULL) */
};

struct proc {
	TAILQ_ENTRY(proc)	p_runq;		/* run, sleep or dead queue */
	TAILQ_ENTRY(proc)	p_tmoq;		/* sleepers with a timeout */
	TAILQ_ENTRY(proc)	p_thr_link;	/* ps_threads */
	LIST_ENTRY(proc)	p_list;		/* allthreads */
	struct process		*p_p;

	pid_t			p_tid;		/* THREAD_PID_OFFSET + n */
	volatile enum pstat	p_stat;
	int			p_flag;		/* P_* */
	int			p_cpu;		/* last cpu */
	const volatile void	*p_wchan;
	const char		*p_wmesg;
	uint64_t		p_sleepend;	/* tick deadline, 0 none */
	uint64_t		p_sleepns;	/* exact deadline (nsecuptime), 0 none */
	uint64_t		p_sleepns_req;	/* set by tsleep_until, taken by the sleep */
	int			p_hrcpu;	/* CPU whose timer is armed for p_sleepns */
	int			p_slptimeo;	/* set when timed out */
	int			p_ontmoq;	/* on tmoq */
	u_int			p_selseen;	/* poll: wakeup generation scanned */
	int			p_selcheck;	/* poll: skip the sleep if it moved */
	int			p_regcpu;	/* still has our FP registers and TLS */
	/* scheduler (kern_synch.c: EEVDF + BORE), under sched_lock */
	uint64_t		p_vruntime;	/* virtual CPU time, ns */
	uint64_t		p_deadline;	/* virtual deadline of the request */
	int64_t			p_vlag;		/* lag kept over a sleep */
	uint64_t		p_vowed;	/* V at which a debt is paid */
	uint64_t		p_exec_start;	/* nsecuptime() when last charged */
	uint64_t		p_woken;	/* cntvct: runnable, no CPU yet; or 0 */
	uint64_t		p_burst;	/* CPU ns since it last slept */
	uint64_t		p_prevburst;	/* smoothed earlier bursts */
	uint32_t		p_weight;	/* from nice + burst score */
	uint32_t		p_lagweight;	/* weight p_vlag was taken at */
	int			p_bscore;	/* BORE: nice levels added */
	char			p_onrq;		/* runnable: in V's average */
	int			p_crit;		/* crit_enter()s: stays on its CPU */
	char			p_queued;	/* on the run queue */
	u_int			p_estcpu;	/* ps: the burst score */
	u_char			p_priority;	/* ps: 50 + 2 * (nice + score) */
	u_char			p_usrpri;	/* same */
	int			p_cpticks;	/* ticks run in this second */
	int			p_wit_n;	/* witness: classes held */
	struct vmspace		*p_vmrd[2];	/* address-space locks held shared */
	int			p_vmrdn[2];	/* ... and how deep */
	struct srwlock		*p_srl[4];	/* srwlocks held shared */
	int			p_srln[4];	/* ... and how deep */
	int			p_fsdepth;	/* mount locks held (vfs_vops.c) */
	int			p_faultio;	/* in a page fault's file read */
	uint16_t		p_wit_held[16];
	uint32_t		p_pctcpu;	/* %cpu, decaying, FSCALE fixed point */

	struct pcb		p_pcb;
	vaddr_t			p_kstack;	/* base of kernel stack */
	struct trapframe	*p_tf;		/* user frame (top of kstack) */
	vaddr_t			p_onfault;	/* copyin/out recovery */

	/* copies of the process's, valid while the thread lives */
	struct vmspace		*p_vmspace;
	struct filedesc		*p_fd;
	struct ucred		*p_ucred;	/* holds a reference */

	sigset_t		p_siglist;	/* pending for this thread */
	sigset_t		p_sigmask;
	sigset_t		p_oldmask;	/* sigsuspend */
	sigset_t		p_sigdivert;	/* __thrsigdivert waits for */
	stack_t			p_sigstk;
	siginfo_t		p_si[NSIG];	/* info for p_siglist */
	int			p_sigwait;	/* signal diverted to us */

	uint64_t		p_pledge;	/* ps_pledge at the system call */
	int			p_pledge_syscall;

	uint64_t		p_uticks, p_sticks;
	struct rucnt		p_ru;
	uint64_t		p_tcb;		/* tpidr_el0 */
	char			p_name[MAXCOMLEN + 1];	/* setthrname */

	/* kqueue: kern_event.c's poll/select emulation (unused by unoq) */
	int			p_ptpass;	/* ptrace: deliver this one untrapped */
	struct kqueue		*p_kq;
	unsigned long		p_kq_serial;
};

#define THREAD_PID_OFFSET	100000

/* p_flag: per thread */
#define P_INKTR		0x00000001	/* in a ktrace op: don't recurse */
#define P_SIGSUSPEND	0x00000008	/* restore p_oldmask after handler */
#define P_SINTR		0x00000080	/* sleep is interruptible */
#define P_SYSTEM	0x00000200	/* kernel thread */
#define P_WEXIT		0x00002000	/* exiting */
#define P_SUSPSINGLE	0x00080000	/* parked for single-threading */
#define P_THREAD	0x04000000	/* not the main thread */
#define P_SUSPSIG	0x08000000	/* stopped for a stop signal */
#define P_WASSTOPPED	0x10000000	/* stopped inside cursig() */

/* ps_flags: per process (OpenBSD values, ps(1) reads them) */
#define PS_CONTROLT	0x00000001	/* has a controlling tty */
#define PS_EXEC		0x00000002	/* did exec */
#define PS_INEXEC	0x00000004	/* exec in progress */
#define PS_EXITING	0x00000008
#define PS_SUGID	0x00000010
#define PS_PPWAIT	0x00000040	/* vfork parent waiting */
#define PS_TRACED	0x00000200
#define PS_WAITED	0x00000400	/* stop reported to parent */
#define PS_SINGLEEXIT	0x00001000	/* other threads must exit */
#define PS_SINGLEUNWIND	0x00002000	/* other threads must park */
#define PS_SYSTEM	0x00010000	/* kernel thread */
#define PS_ZOMBIE	0x00040000	/* dead, waiting for wait4 */
#define PS_CONTINUED	0x20000000	/* continued, not yet waited for */
#define PS_STOPPED	0x40000000	/* stopped by a signal */
#define PS_PLEDGE	0x00100000	/* called pledge(2) */
#define PS_WXNEEDED	0x00200000	/* may map memory writable and executable */
#define PS_EXECPLEDGE	0x00400000	/* so will the next program */
#define PS_LINUX	0x00000080	/* Linux binary: linux_sysent ABI */

/* single_thread_set() modes */
#define SINGLE_UNWIND	0x02		/* others park at the kernel boundary */
#define SINGLE_EXIT	0x03		/* others exit */

/* exit1() flags */
#define EXIT_NORMAL	0x0001		/* the whole process */
#define EXIT_THREAD	0x0002		/* just this thread */

/* ptsignal() types */
#define SPROCESS	0		/* any thread may take it */
#define STHREAD		1		/* this thread (thrkill, faults) */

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

LIST_HEAD(processlist, process);
LIST_HEAD(proclist, proc);
extern struct processlist allprocess, zombprocess;
extern struct proclist allthreads;
extern struct process process0;
extern struct proc proc0;
extern struct process *initprocess;
extern struct spinlock sched_lock;
extern int nprocs;
extern struct forkcnt {		/* kern.forkstat (OpenBSD's forkstat) */
	uint32_t	cnt[4];		/* fork, vfork, __tfork, kthread */
	uint64_t	siz[4];		/* pages */
} forkcnt;

/*
 * proctree_mtx: allprocess, zombprocess, allthreads, pgrps and sessions
 * (lists, counts, pg_jobc, s_leader), ps_pptr/ps_children/ps_pgrp, pid and
 * tid allocation, nprocs, a tty's t_pgrp/t_session.  A spinning mutex,
 * held briefly and never across a sleep.  A process stays allocated while
 * it is held, or while the process is held (process_hold), which is how
 * code that sleeps (copyout, ptrace I/O) keeps one.
 */
extern struct mutex proctree_mtx;
#define PROCTREE_LOCK()		mtx_enter(&proctree_mtx)
#define PROCTREE_UNLOCK()	mtx_leave(&proctree_mtx)
#define PROCTREE_ASSERT()	MUTEX_ASSERT_LOCKED(&proctree_mtx)
void		 process_hold(struct process *);
void		 process_rele(struct process *);

#define P_HASSIBLING(p)	((p)->p_p->ps_threadcnt > 1)

/*
 * p_flag and ps_flags are changed by more than one CPU (the thread itself,
 * single-threading, stops, ptrace, the tty), with or without ps_mtx:
 * every read-modify-write of them is atomic.
 */
#define PFLAG_SET(p, f)		__atomic_or_fetch(&(p)->p_flag, (f), __ATOMIC_RELAXED)
#define PFLAG_CLR(p, f)		__atomic_and_fetch(&(p)->p_flag, ~(f), __ATOMIC_RELAXED)
#define PSFLAG_SET(pr, f)	__atomic_or_fetch(&(pr)->ps_flags, (f), __ATOMIC_RELAXED)
#define PSFLAG_CLR(pr, f)	__atomic_and_fetch(&(pr)->ps_flags, ~(f), __ATOMIC_RELAXED)

/* kern_proc.c */
struct process	*prfind(pid_t);
struct proc	*tfind(pid_t);
struct pgrp	*pgfind(pid_t);
struct process	*process_alloc(void);
void		 process_free(struct process *);
struct proc	*thread_alloc(void);
void		 thread_free(struct proc *);
pid_t		 pid_alloc(void);
pid_t		 tid_alloc(void);
void		 process_addthread(struct process *, struct proc *);
void		 process_removethread(struct process *, struct proc *);
void		 process_zap_unlink(struct process *);
void		 process_zap_free(struct process *);
int		 enterpgrp(struct process *, pid_t, int mksess);
struct pgrp_prealloc {
	struct pgrp	*pg;
	struct session	*s;
};
void		 pgrp_prealloc(struct pgrp_prealloc *, int mksess);
void		 pgrp_prealloc_free(struct pgrp_prealloc *);
int		 enterpgrp_locked(struct process *, pid_t, int mksess,
		    struct pgrp_prealloc *);
void		 leavepgrp(struct process *);
void		 proc_init(void);
void		 pgsignal(struct pgrp *, int sig, int checkctty);
void		 fixjobc(struct process *, struct pgrp *, int);
struct ucred	*crget(void);
struct ucred	*crdup(struct ucred *);
void		 crfree(struct ucred *);
void		 crhold(struct ucred *);
void		 proc_setcred(struct proc *, struct ucred *);
void		 refreshcreds(struct proc *);
int		 suser(struct proc *);

/* kern_synch.c */
int	 tsleep(const volatile void *, int pri, const char *, int timo);
int	 tsleep_nsec(const volatile void *, int pri, const char *, uint64_t ns);
int	 tsleep_unless(const volatile void *, int pri, const char *, int timo,
	    int (*done)(const void *), const void *);
int	 tsleep_until(const volatile void *, int pri, const char *, uint64_t deadline);
uint64_t sched_hrexpire(uint64_t now, int cpu);
void	 agtimer_hr_arm(uint64_t deadline_ns);
void	 wakeup(const volatile void *);
void	 wakeup_locked(const volatile void *);	/* sched_lock held */
#define INTR_KEEP	(~0ULL)	/* sleep_interlocked: no mask to restore */
int	 sleep_interlocked(const volatile void *, int, const char *, int,
	    uint64_t (*)(void *), void *);
void	 wakeup_one(const volatile void *);
void	 selrecord(void **);			/* poll: ask to be told */
void	 selwakeup(void **);			/* the event it waits for */
void	 setrunnable(struct proc *);
void	 setrunnable_locked(struct proc *);
void	 sched_add(struct proc *);
void	 mi_switch(void);
void	 yield(void);
void	 sched_init(void);
void	 sched_tick(void);
void	 sched_idle(void) __dead;
void	 sched_pause(void);
extern int kpreempt_mode;		/* kern.1007 */
#define KPREEMPT_OFF	0
#define KPREEMPT_ON	1
#define KPREEMPT_STRESS	2		/* at every interrupt, and more of them */
void	 kpreempt(void);
void	 crit_resched(void);
struct rusage;
void	 rucnt_fill(const struct rucnt *, struct rusage *);
struct ownusage own_usage(const struct process *);
void	 child_usage(struct process *, const struct process *,
	    const struct ownusage *);
void	 need_resched(void);
void	 sched_fork(struct proc *, struct proc *);
void	 sched_userret(void);
void	 sched_start(void);
void	 sched_setnice(struct process *, int);
struct sigaction;
int	 setsigaction(struct proc *, int, const struct sigaction *,
	    struct sigaction *);
struct pollfd;
int	 dopoll(struct proc *, struct pollfd *, u_int, uint64_t, int,
	    const sigset_t *, register_t *);
extern uint32_t sched_loadavg[3];		/* load average, fixed point 2048 */
void	 unsleep(struct proc *);
void	 sched_kick(struct proc *);

/* kern_fork.c */
int	 fork1(struct proc *, int flags, pid_t *);
struct proc *kthread_create(void (*)(void *), void *, const char *);
void	 kthread_exit(void) __attribute__((noreturn));
#define FORK_VFORK	0x1

/* kern_exit.c */
void	 exit1(struct proc *, int xstat, int flags) __dead;
void	 proc_reap(void);
int	 single_thread_set(struct proc *, int mode);
void	 single_thread_clear(struct proc *);
int	 single_thread_check(struct proc *, int deep);
void	 reaper_start(void);

/* kern_sig.c */
void	 psignal(struct proc *, int);
void	 prsignal(struct process *, int);
void	 ptsignal(struct proc *, int, int type);
void	 psignal_info(struct proc *, int, siginfo_t *);
int	 issignal(struct proc *);
void	 postsig(struct proc *, int);
void	 siginit(struct sigacts *);
void	 execsigs(struct proc *);
void	 sigexit(struct proc *, int) __dead;
void	 sigabort(struct proc *);
int	 cursig(struct proc *);
int	 sleep_interrupted(struct proc *);
int	 sleep_signal_check(struct proc *);
void	 child_stopped(struct proc *);
void	 proc_stop_check(struct proc *);

/* machine dependent */
void	 cpu_switchto(struct proc *old, struct proc *new);
void	 cpu_fork(struct proc *parent, struct proc *child,
	    void (*func)(void *), void *arg);
void	 cpu_exec_setregs(struct proc *, vaddr_t entry, vaddr_t sp);
void	 cpu_user_detach(void);
void	 sendsig(struct proc *, int sig, sigset_t mask, siginfo_t *);
void	 proc_trampoline(void);
void	 userret(struct trapframe *);

int	 sched_lock_held(void);
#endif
