#ifndef _SYS_LOCK_H_
#define _SYS_LOCK_H_
#include <machine/cpufunc.h>
/*
 * Spinlocks disable interrupts on the local CPU while held, so they are
 * safe against interrupt handlers.  Nesting saves/restores DAIF.
 */
struct spinlock {
	volatile uint32_t	locked;
	uint64_t		saved_daif;
	int			owner;
};

void	spin_lock_wait(struct spinlock *);	/* kern_waitstat.c */

static inline void
spin_lock(struct spinlock *l)
{
	uint64_t daif = intr_disable();
	if (__atomic_exchange_n(&l->locked, 1, __ATOMIC_ACQUIRE))
		spin_lock_wait(l);
	l->saved_daif = daif;
	l->owner = cpu_number();
}

static inline int
spin_trylock(struct spinlock *l)
{
	uint64_t daif = intr_disable();
	if (__atomic_exchange_n(&l->locked, 1, __ATOMIC_ACQUIRE)) {
		intr_restore(daif);
		return 0;
	}
	l->saved_daif = daif;
	l->owner = cpu_number();
	return 1;
}

static inline void
spin_unlock(struct spinlock *l)
{
	uint64_t daif = l->saved_daif;
	l->owner = -1;
	__atomic_store_n(&l->locked, 0, __ATOMIC_RELEASE);
	intr_restore(daif);
}

/* By this CPU?  With interrupts off, so that it means us. */
static inline int
spin_held_here(struct spinlock *l)
{
	return l->locked && l->owner == cpu_number();
}

static inline int
spin_held(struct spinlock *l)
{
	uint64_t daif = intr_disable();
	int held = spin_held_here(l);

	intr_restore(daif);
	return held;
}
#endif
