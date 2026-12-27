#ifndef _SYS_UNOQ_SYSCTL_H_
#define _SYS_UNOQ_SYSCTL_H_
/*
 * unoq-private kern.* nodes, far above OpenBSD's KERN_MAXID.  Shared by
 * the kernel and userland: fixed-width types only.  kern.1000/1001 were
 * the giant lock's statistics and switch; retired with it.
 */
#include <sys/types.h>

#define KERN_SCHED_BORE		1002	/* int: 1 BORE burst penalty on, 0 off */
#define KERN_HUGEFAULTS		1004	/* int: 1 back big anonymous memory with 2 MiB pages */
#define KERN_FAULTPROF		1003	/* struct faultprof; write 1/0 to turn on/off (resets) */

#define KERN_DEEPIDLE		1005	/* struct deepidle per CPU; write 1/0: on/off */
/*	KERN_WAITSTAT		1006	   struct waitinfo (sys/waitstat.h) */
#define KERN_KPREEMPT		1007	/* struct kpreemptinfo; write 0-2: the mode */

#define KERN_INTRLOAD		1008	/* struct intrload per device interrupt */

struct intrload {
	char		il_name[16];
	int32_t		il_irq;
	int32_t		il_pad;
	uint64_t	il_count;
	uint64_t	il_ns;		/* spent in its handler */
};

/* threads stopped inside the kernel, on the way out of an interrupt */
struct kpreemptinfo {
	uint64_t	kp_mode;	/* 0 off, 1 on, 2 at every interrupt */
	uint64_t	kp_count;
	uint64_t	kp_moved;	/* went on on another CPU */
};

/* what a CPU's power was off for (kern.1005) */
struct deepidle {
	uint64_t	di_count;
	uint64_t	di_ns;
};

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

#endif
