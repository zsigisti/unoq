#ifndef _MACHINE_CPU_H_
#define _MACHINE_CPU_H_
#include <sys/param.h>
#include <machine/frame.h>

struct proc;
struct pmap;

struct cpu_info {
	int		ci_cpuid;	/* must be first: cpu_number() */
	int		ci_flags;
	uint64_t	ci_mpidr;
	struct proc	*ci_curproc;
	struct proc	*ci_idleproc;
	int		ci_want_resched;
	int		ci_loadregs;	/* curproc's FP registers and TLS */
	struct proc	*ci_regproc;	/* whose it still has */
	uint64_t	ci_ticks;
	uint64_t	ci_idle_ticks;
	uint64_t	ci_cp_time[6];	/* CP_USER..CP_IDLE ticks (kern.cpustats) */
	vaddr_t		ci_boot_stack;
	volatile int	ci_running;
	struct pmap	*ci_curpm;	/* user pmap in TTBR0, or NULL */
	int		ci_idepth;	/* inside intr_dispatch (lock checks) */
	volatile int	ci_smr_depth;	/* SMR read sections entered */
	volatile uint64_t ci_smr_seq;	/* bumped when the outermost one ends */
	uint64_t	ci_nswitch;	/* mi_switch() calls (stall watchdog) */
	uint64_t	ci_stall_seen;	/* ci_nswitch at the last tick */
	uint32_t	ci_stall_ticks;	/* ticks in the kernel since then */
	volatile int	ci_idle;	/* waiting for an interrupt (agtimer.c) */
	/* counted by this CPU only (kern.intrcnt, vm.uvmexp: vmstat) */
	uint64_t	ci_nclock;	/* timer interrupts */
	uint64_t	ci_nipi;	/* interrupts from other CPUs */
	uint64_t	ci_nintr;	/* interrupts from devices */
	uint64_t	ci_nswtch;	/* switches to another thread */
	uint64_t	ci_nsyscall;
	uint64_t	ci_intrtime;	/* in interrupts, counter ticks */
	uint64_t	ci_intrticked;	/* of it, in ci_cp_time already */
	uint64_t	ci_nkpreempt;	/* threads stopped inside the kernel */
	uint64_t	ci_nkmoved;	/* and gone on here from another CPU */
	int		ci_giveup;	/* kpreempt_mode stress: not the same again */
	uint64_t	ci_nfault;	/* page faults */
	uint64_t	ci_ndeep;	/* times its power was off */
	uint64_t	ci_deepns;	/* and for how long */
};
#define CPUF_PRESENT	0x1
#define CPUF_RUNNING	0x2

extern struct cpu_info cpu_info[MAXCPUS];

static inline struct cpu_info *
curcpu(void)
{
	struct cpu_info *ci;
	__asm volatile("mrs %0, tpidr_el1" : "=r"(ci));
	return ci;
}

_Static_assert(__builtin_offsetof(struct cpu_info, ci_curproc) == CI_CURPROC,
    "vectors.S");

/*
 * The running thread, in SP_EL0 while in the kernel.  A thread can be moved
 * to another CPU at any interrupt (kpreempt), so this has to be a single
 * instruction, and what curcpu() returns is only good for a hint, or with
 * interrupts off, or between crit_enter() and crit_exit().
 */
static inline struct proc *
get_curproc(void)
{
	struct proc *p;
	/* not volatile: it is the same all along for whoever asks */
	__asm("mrs %0, sp_el0" : "=r"(p));
	return p;
}

#define curproc	get_curproc()

static inline void
set_curproc(struct cpu_info *ci, struct proc *p)
{
	ci->ci_curproc = p;
	__asm volatile("msr sp_el0, %0" :: "r"(p) : "memory");
}

int	in_interrupt(void);
void	cpu_regs_save(void);		/* vm_machdep.c */
void	cpu_regs_drop(struct proc *);
void	cpu_regs_load(void);

void	ipi_handler(int, struct trapframe *);
void	cpu_boot_secondaries(void);
void	cpu_idle(void);
extern uint64_t	deep_after;	/* idle for so many ns: power off; 0 never */
extern int	deep_on;	/* kern.1005 */
int	agtimer_idle_enter(void);
void	agtimer_idle_exit(void);
void	cpu_deep_idle(void);
void	cpu_times(int, uint64_t [6]);
uint64_t cpu_hwcap(void);
#endif
