#ifndef _SYS_MUTEX_H_
#define _SYS_MUTEX_H_
/*
 * mutex(9) on unoq: a spinlock that masks interrupts, so it is safe to
 * share with interrupt handlers.  The IPL argument is accepted and
 * ignored (every mutex blocks all interrupts on its CPU).
 */
#include <sys/lock.h>
#include <machine/intr.h>

struct mutex {
	struct spinlock	mtx_lock;
	const char	*mtx_name;
	void		*mtx_caller;	/* who took it (spin report) */
	void		*mtx_wkey;	/* witness class: init site */
};

#define MUTEX_INITIALIZER(ipl)		{ { 0, 0, -1 }, NULL, NULL, NULL }
#define MUTEX_INITIALIZER_FLAGS(ipl, name, flags) { { 0, 0, -1 }, (name), NULL, NULL }
#define mtx_init(m, ipl)		_mtx_init((m), (ipl))
#define mtx_init_flags(m, ipl, name, flags) _mtx_init((m), (ipl))
#define mtx_owned(m)			spin_held(&(m)->mtx_lock)
#define MUTEX_ASSERT_LOCKED(m) \
	KASSERT(mtx_owned(m))
#define MUTEX_ASSERT_UNLOCKED(m) \
	KASSERT(!mtx_owned(m))

void	_mtx_init(struct mutex *, int);
void	mtx_enter(struct mutex *);
int	mtx_enter_try(struct mutex *);
void	mtx_leave(struct mutex *);

int	msleep(const volatile void *, struct mutex *, int, const char *, int);
int	msleep_until(const volatile void *, struct mutex *, int, const char *,
	    uint64_t);
int	msleep_nsec(const volatile void *, struct mutex *, int, const char *,
	    uint64_t);
#endif
