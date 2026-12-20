#ifndef _SYS_TASK_H_
#define _SYS_TASK_H_
/*
 * task(9) on unoq: each taskq is a set of kernel threads that run queued
 * tasks with the giant lock held.  task_add() is safe from interrupt
 * context.
 */
#include <sys/types.h>
#include <sys/queue.h>

struct taskq;

struct task {
	TAILQ_ENTRY(task) t_entry;
	void		(*t_func)(void *);
	void		*t_arg;
	unsigned int	t_flags;
};

#define TASK_ONQUEUE		1
#define TASK_BARRIER		2
#define TASKQ_MPSAFE		(1 << 0)
#define TASKQ_MPSAFE_ALL	TASKQ_MPSAFE
/*
 * unoq: run the threads without the giant lock.  TASKQ_MPSAFE alone does
 * not, because OpenBSD code sets it where it relies on locks unoq does
 * not have yet; each user is switched over on its own (softnet first).
 */
#define TASKQ_UNLOCKED		(1 << 8)

#define TASK_INITIALIZER(_f, _a)	{ { NULL, NULL }, (_f), (_a), 0 }
#define task_pending(_t)		((_t)->t_flags & TASK_ONQUEUE)

TAILQ_HEAD(task_list, task);

extern struct taskq *const systq;
extern struct taskq *const systqmp;

void		 taskq_init(void);
struct taskq	*taskq_create(const char *, unsigned int, int, unsigned int);
void		 taskq_destroy(struct taskq *);
void		 taskq_barrier(struct taskq *);
void		 taskq_del_barrier(struct taskq *, struct task *);
void		 task_set(struct task *, void (*)(void *), void *);
int		 task_add(struct taskq *, struct task *);
int		 task_del(struct taskq *, struct task *);
#endif
