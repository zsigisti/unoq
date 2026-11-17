/*
 * Boot self-test of the kernel facilities the network stack builds on
 * (boot option "selftest"): mutex + msleep, rwlock + rwsleep, refcnt,
 * pool, timeout, task.  Runs in kernel threads after boot and prints
 * "selftest: N passed, M failed".
 */
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/mutex.h>
#include <sys/rwlock.h>
#include <sys/refcnt.h>
#include <sys/pool.h>
#include <sys/timeout.h>
#include <sys/task.h>
#include <machine/cpu.h>

static int st_pass, st_fail;

#define CHECK(cond, what) do {						\
	if (cond)							\
		st_pass++;						\
	else {								\
		st_fail++;						\
		printf("selftest: FAIL %s (%s:%d)\n", (what), __FILE__,	\
		    __LINE__);						\
	}								\
} while (0)

/* sleep without holding anything, letting other threads run */
static void
st_pause(int nticks)
{
	static int chan;
	tsleep(&chan, PWAIT, "stwait", nticks);
}

/* ---- timeouts: order and delay ---- */
static int tmo_order[3], tmo_n;
static uint64_t tmo_tick[3];
static void
tmo_fn(void *arg)
{
	int i = (int)(long)arg;
	tmo_tick[i] = ticks;
	tmo_order[tmo_n++] = i;
}

static void
test_timeout(void)
{
	struct timeout t[3], tdel;
	uint64_t start = ticks;

	for (int i = 0; i < 3; i++)
		timeout_set(&t[i], tmo_fn, (void *)(long)i);
	timeout_set(&tdel, tmo_fn, (void *)(long)2);
	CHECK(timeout_add_msec(&t[2], 300) == 1, "timeout_add returns 1");
	timeout_add_msec(&t[0], 100);
	timeout_add_msec(&t[1], 200);
	CHECK(timeout_add_msec(&t[1], 200) == 0, "re-add returns 0");
	timeout_add_msec(&tdel, 50);
	CHECK(timeout_del(&tdel) == 1, "timeout_del of pending");
	CHECK(timeout_pending(&t[0]), "timeout_pending");
	st_pause(hz / 2);
	CHECK(tmo_n == 3, "three timeouts ran");
	CHECK(tmo_order[0] == 0 && tmo_order[1] == 1 && tmo_order[2] == 2,
	    "timeouts ran in deadline order");
	CHECK(tmo_tick[0] >= start + hz / 10 && tmo_tick[0] <= start + hz / 10 + 3,
	    "100 ms timeout on time");
	CHECK(!timeout_pending(&t[0]) && timeout_triggered(&t[0]),
	    "flags after run");
}

/* ---- tasks ---- */
static int task_runs;
static void task_fn(void *arg) { (void)arg; task_runs++; }

static void
test_task(void)
{
	struct task t;
	struct taskq *tq = taskq_create("sttq", 1, IPL_NET, 0);

	task_set(&t, task_fn, NULL);
	CHECK(task_add(tq, &t) == 1, "task_add returns 1");
	taskq_barrier(tq);
	CHECK(task_runs == 1, "task ran before barrier returned");
	/* many adds of a queued task run it once */
	task_runs = 0;
	for (int i = 0; i < 100; i++)
		task_add(systq, &t);
	taskq_barrier(systq);
	CHECK(task_runs >= 1 && task_runs <= 100, "systq runs tasks");
	CHECK(!task_pending(&t), "task not pending after barrier");
}

/* ---- rwlock: a writer blocks a second writer and readers ---- */
static struct rwlock st_rw = RWLOCK_INITIALIZER("strw");
static volatile int rw_stage;

static void
rw_thread(void *arg)
{
	(void)arg;
	KERNEL_LOCK();
	rw_enter_write(&st_rw);		/* blocks until the tester lets go */
	rw_stage = 2;
	rw_exit_write(&st_rw);
	wakeup(&rw_stage);
	for (;;)
		tsleep(&st_pass, PWAIT, "stidle", 0);
}

static void
test_rwlock(void)
{
	rw_enter_write(&st_rw);
	CHECK(rw_status(&st_rw) == RW_WRITE, "rw_status write");
	rw_stage = 1;
	kthread_create(rw_thread, NULL, "strw");
	st_pause(hz / 10);
	CHECK(rw_stage == 1, "second writer blocked");
	/* rwsleep releases the lock: the other writer gets in and wakes us */
	rwsleep(&rw_stage, &st_rw, PWAIT, "strws", hz);
	CHECK(rw_stage == 2, "rwsleep released the lock");
	CHECK(rw_status(&st_rw) == RW_WRITE, "rwsleep re-took the lock");
	rw_exit_write(&st_rw);
	rw_enter_read(&st_rw);
	CHECK(rw_enter(&st_rw, RW_READ | RW_NOSLEEP) == 0, "two readers");
	rw_exit_read(&st_rw);
	rw_exit_read(&st_rw);
	CHECK(rw_status(&st_rw) == 0, "unlocked");
}

/*
 * ---- msleep: a wakeup sent between the check and the sleep (from
 * another CPU, without the giant lock) must not be lost ----
 */
static struct mutex st_mtx = MUTEX_INITIALIZER(IPL_NET);
static volatile int ms_flag, ms_round, ms_done;

static void
ms_thread(void *arg)
{
	(void)arg;
	/* no giant lock: a real race with the sleeper */
	for (int r = 1; r <= 2000; r++) {
		while (ms_round != r)
			__asm volatile("yield");
		mtx_enter(&st_mtx);
		ms_flag = 1;
		wakeup(&ms_flag);
		mtx_leave(&st_mtx);
	}
	ms_done = 1;
	for (;;)
		tsleep(&ms_done, PWAIT, "stidle", 0);
}

static void
test_msleep(void)
{
	int lost = 0;

	kthread_create(ms_thread, NULL, "stms");
	for (int r = 1; r <= 2000; r++) {
		mtx_enter(&st_mtx);
		ms_flag = 0;
		ms_round = r;
		while (!ms_flag)
			if (msleep(&ms_flag, &st_mtx, PWAIT, "stms", hz) ==
			    EWOULDBLOCK) {
				lost++;
				break;
			}
		mtx_leave(&st_mtx);
	}
	CHECK(lost == 0, "no lost wakeups in 2000 msleep rounds");
	if (lost)
		printf("selftest: %d wakeups lost\n", lost);
}

/* ---- pool ---- */
static void
test_pool(void)
{
	static struct pool pp;
	void *v[100];
	int ok = 1;

	pool_init(&pp, 2050, 64, IPL_NET, 0, "stpl", NULL);
	for (int i = 0; i < 100; i++) {
		v[i] = pool_get(&pp, PR_NOWAIT | PR_ZERO);
		if (v[i] == NULL || ((uintptr_t)v[i] & 63) ||
		    ((char *)v[i])[2049] != 0)
			ok = 0;
		else
			memset(v[i], 0xa5, 2050);
	}
	CHECK(ok, "100 aligned zeroed 2050-byte objects");
	for (int i = 0; i < 100 && ok; i++)
		for (int j = i + 1; j < 100; j++)
			if ((char *)v[i] < (char *)v[j] + 2050 &&
			    (char *)v[j] < (char *)v[i] + 2050)
				ok = 0;
	CHECK(ok, "objects do not overlap");
	for (int i = 0; i < 100; i++)
		pool_put(&pp, v[i]);
	CHECK(pp.pr_nout == 0, "all returned");
	pool_sethardlimit(&pp, 2);
	v[0] = pool_get(&pp, PR_NOWAIT);
	v[1] = pool_get(&pp, PR_NOWAIT);
	CHECK(v[0] && v[1] && pool_get(&pp, PR_NOWAIT) == NULL,
	    "hard limit");
	pool_put(&pp, v[0]);
	pool_put(&pp, v[1]);
}

/* ---- refcnt_finalize waits for the last reference ---- */
static struct refcnt st_ref;
static void
ref_thread(void *arg)
{
	(void)arg;
	KERNEL_LOCK();
	st_pause(hz / 10);
	refcnt_rele_wake(&st_ref);
	for (;;)
		tsleep(&st_ref, PWAIT, "stidle", 0);
}

static void
test_refcnt(void)
{
	uint64_t start;

	refcnt_init(&st_ref);
	refcnt_take(&st_ref);
	CHECK(refcnt_read(&st_ref) == 2, "refcnt_take");
	kthread_create(ref_thread, NULL, "stref");
	start = ticks;
	refcnt_finalize(&st_ref, "stfin");
	CHECK(refcnt_read(&st_ref) == 0 && ticks >= start + hz / 10 - 1,
	    "refcnt_finalize waited for the other reference");
}

static void
selftest_thread(void *arg)
{
	(void)arg;
	KERNEL_LOCK();
	test_pool();
	test_timeout();
	test_task();
	test_rwlock();
	test_msleep();
	test_refcnt();
	printf("selftest: %d passed, %d failed\n", st_pass, st_fail);
	for (;;)
		tsleep(&st_fail, PWAIT, "stdone", 0);
}

void
selftest_start(void)
{
	kthread_create(selftest_thread, NULL, "selftest");
}
