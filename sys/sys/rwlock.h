#ifndef _SYS_RWLOCK_H_
#define _SYS_RWLOCK_H_
/*
 * rwlock(9) on unoq: a sleeping reader/writer lock.  Its state is guarded
 * by its own spinlock (rwl_spin), so callers need not hold the giant
 * lock; waiters sleep with the spinlock as interlock.  Never use from
 * interrupt context.
 */
#include <sys/types.h>
#include <sys/lock.h>

struct proc;

struct rwlock {
	struct spinlock	 rwl_spin;	/* guards the fields below */
	struct proc	*rwl_owner;	/* writer, or NULL */
	unsigned	 rwl_readers;
	unsigned	 rwl_waiters;
	const char	*rwl_name;
};

#define RW_WRITE		0x0001UL
#define RW_READ			0x0002UL
#define RW_DOWNGRADE		0x0004UL
#define RW_UPGRADE		0x0005UL
#define RW_OPMASK		0x0007UL
#define RW_INTR			0x0010UL
#define RW_SLEEPFAIL		0x0020UL
#define RW_NOSLEEP		0x0040UL
#define RW_RECURSEFAIL		0x0080UL
#define RW_DUPOK		0x0100UL
#define RW_WRITE_OTHER		0x0100UL	/* rw_status() */

#define RWLOCK_INITIALIZER(name)	{ { 0, 0, -1 }, NULL, 0, 0, (name) }
#define rw_init(rwl, name)		_rw_init_flags((rwl), (name), 0, NULL)
#define rw_init_flags(rwl, name, f)	_rw_init_flags((rwl), (name), (f), NULL)

void	_rw_init_flags(struct rwlock *, const char *, int, void *);
void	rw_enter_read(struct rwlock *);
void	rw_enter_write(struct rwlock *);
void	rw_exit_read(struct rwlock *);
void	rw_exit_write(struct rwlock *);
int	rw_enter(struct rwlock *, int);
void	rw_exit(struct rwlock *);
int	rw_status(struct rwlock *);
void	rw_assert_wrlock(struct rwlock *);
void	rw_assert_rdlock(struct rwlock *);
void	rw_assert_anylock(struct rwlock *);
void	rw_assert_unlocked(struct rwlock *);

static inline int
rw_read_held(struct rwlock *rwl)
{
	return rw_status(rwl) == RW_READ;
}
static inline int
rw_write_held(struct rwlock *rwl)
{
	return rw_status(rwl) == RW_WRITE;
}
static inline int
rw_lock_held(struct rwlock *rwl)
{
	int st = rw_status(rwl);
	return st == RW_READ || st == RW_WRITE;
}

int	rwsleep(const volatile void *, struct rwlock *, int, const char *, int);
int	rwsleep_nsec(const volatile void *, struct rwlock *, int, const char *,
	    uint64_t);
#endif
