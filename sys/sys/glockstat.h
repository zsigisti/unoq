#ifndef _SYS_GLOCKSTAT_H_
#define _SYS_GLOCKSTAT_H_
/*
 * Giant-lock statistics, read with sysctl kern.1000 (KERN_GLOCKSTAT,
 * unoq-private, far above OpenBSD's KERN_MAXID).  Writing anything to
 * it (root only) resets the counters.  userland/glockstat prints it.
 * Shared by the kernel and userland: fixed-width types only.
 *
 * Times are in generic-timer counter ticks (gs_freq per second).  Every
 * field is written by the giant-lock holder, so a read made under the
 * lock (the sysctl handler holds it) is a consistent snapshot.
 */
#include <sys/types.h>

#define KERN_GLOCKSTAT		1000
#define KERN_SYSCALL_NOLOCK	1001	/* int: 1 lock-free syscalls on, 0 off */
#define KERN_SCHED_BORE		1002	/* int: 1 BORE burst penalty on, 0 off */
#define KERN_FAULTPROF		1003	/* struct faultprof; write 1/0 to turn on/off (resets) */
#define GLOCKSTAT_VERSION	1

/* page-fault phase profile (kern.1003), counter ticks summed over faults */
struct faultprof {
	uint64_t	fp_on;
	uint64_t	fp_freq;	/* counter ticks per second */
	uint64_t	fp_faults;	/* uvm_fault calls */
	uint64_t	fp_zfod;	/* of those: new zero-filled pages */
	uint64_t	fp_total;	/* uvm_fault, entry to exit */
	uint64_t	fp_lock;	/* taking the address-space lock */
	uint64_t	fp_lookup;	/* finding the map entry */
	uint64_t	fp_walked;	/* map entries visited by the lookups */
	uint64_t	fp_alloc;	/* page allocation (zero-fill: with memset) */
	uint64_t	fp_zero;	/* of fp_alloc: the memset */
	uint64_t	fp_enter;	/* pmap_enter */
	uint64_t	fp_faruns;	/* fault-around reads (always counted) */
	uint64_t	fp_famaps;	/* pages they mapped */
};

#define GLS_NHIST	32	/* hold time: bucket i = [2^i, 2^(i+1)) ticks */
#define GLS_NTOP	8	/* longest holders, one entry per site */

/* gt_site: >= 0 is an OpenBSD syscall number, otherwise one of these */
#define GLS_SITE_KTHREAD	(-1)	/* kernel thread: see gt_comm */
#define GLS_SITE_FAULT		(-2)	/* user page fault (trap.c) */
#define GLS_SITE_USER		(-3)	/* user thread outside a syscall */
#define GLS_SITE_BOOT		(-4)	/* no curproc: boot, idle loop */
#define GLS_SITE_LINUX		(-5)	/* Linux-ABI syscall */

struct glockstat_top {
	uint64_t	gt_max;		/* longest hold, ticks */
	uint64_t	gt_count;	/* holds longer than the table minimum */
	int32_t		gt_site;
	int32_t		gt_tid;		/* last thread seen there */
	char		gt_comm[24];	/* process name of that thread */
	char		gt_what[24];	/* syscall name, or the site kind */
};

struct glockstat {
	uint32_t	gs_version;
	uint32_t	gs_ncpu;
	uint64_t	gs_freq;	/* counter ticks per second */
	uint64_t	gs_since;	/* counter at boot or last reset */
	uint64_t	gs_now;		/* counter when read */
	uint64_t	gs_acquire;	/* outermost acquisitions */
	uint64_t	gs_contended;	/* acquisitions that had to spin */
	uint64_t	gs_spin;	/* ticks spent spinning, total */
	uint64_t	gs_spin_max;
	uint64_t	gs_hold;	/* ticks held, total */
	uint64_t	gs_hold_max;
	uint64_t	gs_sys_locked;	/* syscalls run under the giant lock */
	uint64_t	gs_sys_unlocked; /* syscalls run without it */
	uint64_t	gs_intr;	/* taken in interrupt context: a bug */
	uint64_t	gs_intr_pc;	/* caller of the first such KERNEL_LOCK */
	uint64_t	gs_hist[GLS_NHIST];
	struct glockstat_top gs_top[GLS_NTOP];
};

#ifdef _KERNEL
struct proc;
int	glockstat_sysctl(struct proc *, void *, size_t *, void *, size_t);
void	glockstat_syscall_locked(void);
void	glockstat_syscall_unlocked(void);
extern int syscall_nolock_on;
#endif
#endif
