#ifndef _SYS_CRIT_H_
#define _SYS_CRIT_H_
/* Critical sections: see kpreempt() in kern_synch.c. */
#include <sys/proc.h>
#include <machine/cpu.h>

/*
 * Between these two nobody takes the CPU away from this thread and it stays
 * where it is, so it may use its CPU's data.  Interrupts still come, and it
 * may not sleep.  They nest.
 */
static inline void
crit_enter(void)
{
	curproc->p_crit++;
	__asm volatile("" ::: "memory");
}

static inline void
crit_exit(void)
{
	__asm volatile("" ::: "memory");
	if (--curproc->p_crit == 0 && kpreempt_mode != KPREEMPT_OFF &&
	    curcpu()->ci_want_resched)
		crit_resched();
}
#endif
