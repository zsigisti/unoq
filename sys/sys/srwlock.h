/*
 * srwlock: a sleeping reader/writer lock that one thread may take again
 * while it holds it, in either mode, without waiting:
 *  - exclusive while exclusive: nests (depth);
 *  - shared while exclusive: nests into the exclusive hold;
 *  - shared while shared: nests (a per-thread record, so a queued writer
 *    can't block a reader against itself);
 *  - exclusive while shared: a bug, panics (it would wait for itself).
 * Writers queue ahead of new readers.  Held across sleeps.  For file
 * system locks, where a read or write can fault on a mapped page of a
 * file on the same file system (the fault reads it under the shared lock).
 */
#ifndef _SYS_SRWLOCK_H_
#define _SYS_SRWLOCK_H_
#include <sys/lock.h>

struct proc;

struct srwlock {
	struct spinlock	 sl_spin;
	struct proc	*sl_owner;	/* exclusive holder */
	int		 sl_depth;	/* its recursion */
	int		 sl_readers;	/* threads holding it shared */
	int		 sl_waiters;	/* sleeping for shared */
	int		 sl_wwaiting;	/* sleeping for exclusive */
	const char	*sl_name;
};

#define SRWLOCK_INITIALIZER(name) \
	{ .sl_spin = { .owner = -1 }, .sl_name = (name) }

#define SRWL_NSHARED	4	/* srwlocks one thread can hold shared */

void	srw_init(struct srwlock *, const char *);
void	srw_enter(struct srwlock *);		/* exclusive */
void	srw_enter_shared(struct srwlock *);
/* shared, waiting only for an active exclusive holder, not queued ones */
void	srw_enter_shared_nowq(struct srwlock *);
void	srw_exit(struct srwlock *);		/* either mode */
int	srw_held(struct srwlock *);		/* by curproc, either mode */
int	srw_held_excl(struct srwlock *);
/*
 * Sleep on chan, letting go of an exclusive hold however deep it is, and
 * take it back the same way after (as rwsleep).  No wakeup is lost.
 */
int	srw_sleep(const volatile void *chan, struct srwlock *, int pri,
	    const char *wmesg, int timo);
#endif
