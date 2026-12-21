#ifndef _SYS_TIMEOUT_H_
#define _SYS_TIMEOUT_H_
/*
 * timeout(9) on unoq: a tick-based list checked from hardclock on CPU 0;
 * due callbacks run in the softclock kernel thread (as if every timeout
 * were TIMEOUT_PROC), so they may sleep and take rwlocks.  No lock is
 * held around a callback: each locks what it touches.
 */
#include <sys/types.h>
#include <sys/queue.h>
#include <sys/time.h>

struct timeout {
	TAILQ_ENTRY(timeout) to_list;
	void	(*to_func)(void *);
	void	*to_arg;
	uint64_t to_time;		/* tick to run at */
	int	 to_flags;
	int	 to_kclock;
};

#define TIMEOUT_PROC		0x01
#define TIMEOUT_ONQUEUE		0x02
#define TIMEOUT_INITIALIZED	0x04
#define TIMEOUT_TRIGGERED	0x08
#define TIMEOUT_MPSAFE		0x10

#define KCLOCK_NONE	(-1)
#define KCLOCK_UPTIME	0
#define KCLOCK_MAX	1

#define timeout_pending(to)	((to)->to_flags & TIMEOUT_ONQUEUE)
#define timeout_initialized(to)	((to)->to_flags & TIMEOUT_INITIALIZED)
#define timeout_triggered(to)	((to)->to_flags & TIMEOUT_TRIGGERED)

#define TIMEOUT_INITIALIZER_FLAGS(_fn, _arg, _kclock, _flags) {	\
	.to_func = (_fn), .to_arg = (_arg), .to_kclock = (_kclock),	\
	.to_flags = (_flags) | TIMEOUT_INITIALIZED }
#define TIMEOUT_INITIALIZER(_f, _a) \
	TIMEOUT_INITIALIZER_FLAGS((_f), (_a), KCLOCK_NONE, 0)

void	timeout_set(struct timeout *, void (*)(void *), void *);
void	timeout_set_flags(struct timeout *, void (*)(void *), void *, int, int);
void	timeout_set_proc(struct timeout *, void (*)(void *), void *);
int	timeout_add(struct timeout *, int);
int	timeout_add_tv(struct timeout *, const struct timeval *);
int	timeout_add_sec(struct timeout *, int);
int	timeout_add_msec(struct timeout *, uint64_t);
int	timeout_add_usec(struct timeout *, uint64_t);
int	timeout_add_nsec(struct timeout *, uint64_t);
int	timeout_abs_ts(struct timeout *, const struct timespec *);
int	timeout_del(struct timeout *);
int	timeout_del_barrier(struct timeout *);
void	timeout_barrier(struct timeout *);
void	timeout_hardclock_update(void);
void	timeout_startup(void);
#endif
