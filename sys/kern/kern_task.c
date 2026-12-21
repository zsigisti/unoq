/* task(9): see sys/task.h. */
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/malloc.h>
#include <sys/mutex.h>
#include <sys/task.h>
#include <machine/cpu.h>

struct taskq {
	const char		*tq_name;
	struct mutex		 tq_mtx;
	TAILQ_HEAD(, task)	 tq_worklist;
	unsigned int		 tq_nthreads;
	void			*tq_running;	/* t_func now (hang report) */
	unsigned int		 tq_flags;
	int			 tq_dying;	/* taskq_destroy: drain, exit */
};

static struct taskq *taskq_all[16];	/* for the hang report */
static int taskq_nall;

void
taskq_report(void)
{
	for (int i = 0; i < taskq_nall; i++)
		if (taskq_all[i]->tq_running)
			printf("hang: taskq %s runs %p\n", taskq_all[i]->tq_name,
			    taskq_all[i]->tq_running);
}

static struct taskq taskq_sys, taskq_sysmp;
struct taskq *const systq = &taskq_sys;
struct taskq *const systqmp = &taskq_sysmp;

static void
taskq_thread(void *arg)
{
	struct taskq *tq = arg;
	struct task *t;

	/* TASKQ_UNLOCKED: tasks take the giant lock themselves if needed */
	if (!(tq->tq_flags & TASKQ_UNLOCKED))
		KERNEL_LOCK();
	mtx_enter(&tq->tq_mtx);
	for (;;) {
		while ((t = TAILQ_FIRST(&tq->tq_worklist)) == NULL) {
			if (tq->tq_dying) {
				/* queue drained: the last one out wakes destroy */
				if (--tq->tq_nthreads == 0)
					wakeup(&tq->tq_nthreads);
				mtx_leave(&tq->tq_mtx);
				kthread_exit();
			}
			msleep(tq, &tq->tq_mtx, PWAIT, tq->tq_name, 0);
		}
		TAILQ_REMOVE(&tq->tq_worklist, t, t_entry);
		t->t_flags &= ~TASK_ONQUEUE;
		tq->tq_running = (void *)t->t_func;
		mtx_leave(&tq->tq_mtx);
		t->t_func(t->t_arg);
		mtx_enter(&tq->tq_mtx);
		tq->tq_running = NULL;
	}
}

static void
taskq_start(struct taskq *tq, const char *name, unsigned int nthreads)
{
	tq->tq_name = name;
	mtx_init(&tq->tq_mtx, IPL_HIGH);
	TAILQ_INIT(&tq->tq_worklist);
	tq->tq_nthreads = nthreads ? nthreads : 1;
	if (taskq_nall < (int)nitems(taskq_all))
		taskq_all[taskq_nall++] = tq;
	for (unsigned int i = 0; i < tq->tq_nthreads; i++)
		kthread_create(taskq_thread, tq, name);
}

void
taskq_init(void)
{
	/*
	 * Neither takes the giant lock: their tasks lock for themselves
	 * (tty tx under t_lock, bpf sigio, SMR, pf purge, art/unp gc, kq).
	 */
	taskq_sys.tq_flags = TASKQ_UNLOCKED;
	taskq_sysmp.tq_flags = TASKQ_UNLOCKED;
	taskq_start(&taskq_sys, "systq", 1);
	taskq_start(&taskq_sysmp, "systqmp", 1);
}

struct taskq *
taskq_create(const char *name, unsigned int nthreads, int ipl,
    unsigned int flags)
{
	struct taskq *tq = malloc(sizeof(*tq), M_DEVBUF, M_WAITOK | M_ZERO);

	(void)ipl;
	/*
	 * softnet runs unlocked (its swaptest segfault was the dangling
	 * vm_hint, not the packet path).  Boot option softnet=giant puts
	 * it back under the giant lock, for bisecting until step 9.
	 */
	if ((flags & TASKQ_UNLOCKED) && cmdline_get("softnet") != NULL &&
	    strcmp(cmdline_get("softnet"), "giant") == 0)
		flags &= ~TASKQ_UNLOCKED;
	tq->tq_flags = flags;
	taskq_start(tq, name, nthreads);
	return tq;
}

void
taskq_destroy(struct taskq *tq)
{
	/* the queued tasks still run; then every thread exits */
	mtx_enter(&tq->tq_mtx);
	tq->tq_dying = 1;
	wakeup(tq);
	while (tq->tq_nthreads > 0)
		msleep(&tq->tq_nthreads, &tq->tq_mtx, PWAIT, "tqdestroy", 0);
	mtx_leave(&tq->tq_mtx);
	for (int i = 0; i < taskq_nall; i++)
		if (taskq_all[i] == tq) {
			taskq_all[i] = taskq_all[--taskq_nall];
			break;
		}
	free(tq, M_DEVBUF, sizeof(*tq));
}

void
task_set(struct task *t, void (*fn)(void *), void *arg)
{
	t->t_func = fn;
	t->t_arg = arg;
	t->t_flags = 0;
}

/* 1 if queued now, 0 if it already was; safe from interrupt context */
int
task_add(struct taskq *tq, struct task *t)
{
	int added = 0;

	mtx_enter(&tq->tq_mtx);
	if (!(t->t_flags & TASK_ONQUEUE)) {
		t->t_flags |= TASK_ONQUEUE;
		TAILQ_INSERT_TAIL(&tq->tq_worklist, t, t_entry);
		added = 1;
		wakeup_one(tq);
	}
	mtx_leave(&tq->tq_mtx);
	return added;
}

int
task_del(struct taskq *tq, struct task *t)
{
	int removed = 0;

	mtx_enter(&tq->tq_mtx);
	if (t->t_flags & TASK_ONQUEUE) {
		TAILQ_REMOVE(&tq->tq_worklist, t, t_entry);
		t->t_flags &= ~TASK_ONQUEUE;
		removed = 1;
	}
	mtx_leave(&tq->tq_mtx);
	return removed;
}

/*
 * Wait until everything queued before now has run, on every thread of
 * the taskq: each thread must pick up one barrier task.
 */
struct taskq_barrier_state {
	struct mutex	mtx;
	unsigned int	left;
	struct proc	*waiter;
};

static void
taskq_barrier_task(void *arg)
{
	struct taskq_barrier_state *bs = arg;

	mtx_enter(&bs->mtx);
	/* keep this thread here until all threads arrived */
	if (--bs->left == 0)
		wakeup(bs);
	else
		while (bs->left > 0)
			msleep(bs, &bs->mtx, PWAIT, "tqbarw", 0);
	mtx_leave(&bs->mtx);
}

void
taskq_barrier(struct taskq *tq)
{
	struct taskq_barrier_state bs;
	struct task t[8];
	unsigned int n = tq->tq_nthreads < 8 ? tq->tq_nthreads : 8;

	mtx_init(&bs.mtx, IPL_HIGH);
	bs.left = n;
	bs.waiter = curproc;
	for (unsigned int i = 0; i < n; i++) {
		task_set(&t[i], taskq_barrier_task, &bs);
		task_add(tq, &t[i]);
	}
	mtx_enter(&bs.mtx);
	while (bs.left > 0)
		msleep(&bs, &bs.mtx, PWAIT, "tqbar", 0);
	mtx_leave(&bs.mtx);
}

void
taskq_del_barrier(struct taskq *tq, struct task *t)
{
	if (task_del(tq, t))
		return;
	taskq_barrier(tq);
}
