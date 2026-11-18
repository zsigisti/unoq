/*
 * Kernel thread tests for librthread.  Run with no arguments for all of
 * them, or name some.  Every test prints one PASS/FAIL line.
 */
#include <sys/types.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <sys/sysctl.h>
#include <sys/futex.h>
#include <errno.h>
#include <stdarg.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

int futex(volatile uint32_t *, int, int, const struct timespec *,
    volatile uint32_t *);

static int failures;

static void
result(const char *name, int ok, const char *fmt, ...)
{
	char buf[200] = "";
	va_list ap;

	if (fmt) {
		va_start(ap, fmt);
		vsnprintf(buf, sizeof(buf), fmt, ap);
		va_end(ap);
	}
	printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", name, *buf ? ": " : "",
	    buf);
	fflush(stdout);
	if (!ok)
		failures++;
}

static double
now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

/* ---- create/join ---- */

static void *
ret_arg(void *arg)
{
	return (void *)((long)arg * 3 + 1);
}

static void
t_create(void)
{
	pthread_t t[16];
	int bad = 0, i, round;

	for (round = 0; round < 20; round++) {
		for (i = 0; i < 16; i++)
			if (pthread_create(&t[i], NULL, ret_arg,
			    (void *)(long)i) != 0)
				bad++;
		for (i = 0; i < 16; i++) {
			void *rv;
			if (pthread_join(t[i], &rv) != 0 ||
			    (long)rv != i * 3 + 1)
				bad++;
		}
	}
	result("create_join", bad == 0, "20 rounds x 16 threads, %d bad", bad);
}

/* ---- mutex + condvar ---- */

#define NTHR	8
#define NITER	20000

static pthread_mutex_t mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static long counter, shadow;
static int turn;

static void *
hammer(void *arg)
{
	for (int i = 0; i < NITER; i++) {
		pthread_mutex_lock(&mtx);
		/* a torn critical section shows as counter != shadow */
		long c = counter;
		shadow++;
		counter = c + 1;
		pthread_mutex_unlock(&mtx);
	}
	return NULL;
}

/* threads take turns in order 0..n-1 through one condvar */
static void *
pingpong(void *arg)
{
	int me = (int)(long)arg;

	for (int i = 0; i < 500; i++) {
		pthread_mutex_lock(&mtx);
		while (turn % 4 != me)
			pthread_cond_wait(&cv, &mtx);
		turn++;
		pthread_cond_broadcast(&cv);
		pthread_mutex_unlock(&mtx);
	}
	return NULL;
}

static void
t_mutex(void)
{
	pthread_t t[NTHR];
	int bad = 0, round, i;

	for (round = 0; round < 10; round++) {
		counter = shadow = 0;
		for (i = 0; i < NTHR; i++)
			pthread_create(&t[i], NULL, hammer, NULL);
		for (i = 0; i < NTHR; i++)
			pthread_join(t[i], NULL);
		if (counter != (long)NTHR * NITER || shadow != counter)
			bad++;
	}
	result("mutex", bad == 0, "10 rounds x %d threads x %d, counter %ld",
	    NTHR, NITER, counter);

	turn = 0;
	for (i = 0; i < 4; i++)
		pthread_create(&t[i], NULL, pingpong, (void *)(long)i);
	for (i = 0; i < 4; i++)
		pthread_join(t[i], NULL);
	result("condvar", turn == 2000, "turn %d (want 2000)", turn);
}

/* ---- SMP: threads running at once ---- */

static volatile int go, stop;
static volatile unsigned long spins[4];

static void *
spinner(void *arg)
{
	int me = (int)(long)arg;

	while (!go)
		;
	while (!stop)
		spins[me]++;
	return NULL;
}

static void
t_smp(void)
{
	pthread_t t[4];
	struct timespec c0, c1;
	double w0, w1, cpu, wall;
	int i, all = 1;

	go = stop = 0;
	for (i = 0; i < 4; i++)
		pthread_create(&t[i], NULL, spinner, (void *)(long)i);
	clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &c0);
	w0 = now();
	go = 1;
	usleep(1000000);
	stop = 1;
	for (i = 0; i < 4; i++)
		pthread_join(t[i], NULL);
	w1 = now();
	clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &c1);
	cpu = (c1.tv_sec - c0.tv_sec) + (c1.tv_nsec - c0.tv_nsec) / 1e9;
	wall = w1 - w0;
	for (i = 0; i < 4; i++)
		if (spins[i] == 0)
			all = 0;
	/* 4 spinners on 4 CPUs: well over 1 CPU-second per second */
	result("smp", all && cpu > 2.0 * wall,
	    "cpu %.2fs in %.2fs wall (%.1f CPUs)", cpu, wall, cpu / wall);
}

/* ---- signals ---- */

static volatile pthread_t handled_by;
static volatile int handled_sig;

static void
handler(int sig)
{
	handled_by = pthread_self();
	handled_sig = sig;
}

static volatile int waited_sig;

static void *
sigwaiter(void *arg)
{
	sigset_t set;
	int sig = 0;

	sigemptyset(&set);
	sigaddset(&set, SIGUSR1);
	if (sigwait(&set, &sig) == 0)
		waited_sig = sig;
	return NULL;
}

static volatile int worker_ready;

static void *
unblocked_worker(void *arg)
{
	sigset_t set;

	sigemptyset(&set);
	sigaddset(&set, SIGUSR2);
	pthread_sigmask(SIG_UNBLOCK, &set, NULL);
	worker_ready = 1;
	while (handled_sig != SIGUSR2)
		usleep(1000);
	return NULL;
}

static void *
idle_worker(void *arg)
{
	while (handled_sig == 0)
		usleep(1000);
	return NULL;
}

static void
t_signals(void)
{
	pthread_t t;
	sigset_t set, old;
	struct sigaction sa;

	/* sigwait: SIGUSR1 blocked everywhere, kill() to the process */
	sigemptyset(&set);
	sigaddset(&set, SIGUSR1);
	sigaddset(&set, SIGUSR2);
	pthread_sigmask(SIG_BLOCK, &set, &old);
	waited_sig = 0;
	pthread_create(&t, NULL, sigwaiter, NULL);
	usleep(100000);
	kill(getpid(), SIGUSR1);
	pthread_join(t, NULL);
	result("sigwait", waited_sig == SIGUSR1, "got %d", waited_sig);

	/* process-directed: only the worker leaves SIGUSR2 unblocked */
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = handler;
	sigaction(SIGUSR2, &sa, NULL);
	sigaction(SIGUSR1, &sa, NULL);
	handled_sig = 0;
	worker_ready = 0;
	pthread_create(&t, NULL, unblocked_worker, NULL);
	while (!worker_ready)
		usleep(1000);
	kill(getpid(), SIGUSR2);
	pthread_join(t, NULL);
	result("process_signal", handled_sig == SIGUSR2 &&
	    pthread_equal(handled_by, t), "taken by the unblocking thread: %s",
	    pthread_equal(handled_by, t) ? "yes" : "no");

	/* pthread_kill: to the worker; main blocks SIGUSR1 meanwhile */
	pthread_sigmask(SIG_SETMASK, &old, NULL);
	handled_sig = 0;
	pthread_create(&t, NULL, idle_worker, NULL);	/* unblocked */
	pthread_sigmask(SIG_BLOCK, &set, NULL);
	usleep(50000);
	pthread_kill(t, SIGUSR1);
	pthread_join(t, NULL);
	pthread_sigmask(SIG_SETMASK, &old, NULL);
	result("pthread_kill", handled_sig == SIGUSR1 &&
	    pthread_equal(handled_by, t), "handler ran in target: %s",
	    pthread_equal(handled_by, t) ? "yes" : "no");

	/* a thread-directed signal stays pending while that thread blocks */
	handled_sig = 0;
	pthread_sigmask(SIG_BLOCK, &set, NULL);
	pthread_kill(pthread_self(), SIGUSR1);
	usleep(50000);
	{
		int before = handled_sig;
		sigset_t pend;
		sigpending(&pend);
		pthread_sigmask(SIG_SETMASK, &old, NULL);
		result("blocked_pending", before == 0 &&
		    sigismember(&pend, SIGUSR1) && handled_sig == SIGUSR1,
		    "before %d pending %d after %d", before,
		    sigismember(&pend, SIGUSR1), handled_sig);
	}
}

/* ---- exit / exec / fork ---- */

static void *
spin_forever(void *arg)
{
	for (;;)
		;
}

static void *
sleep_forever(void *arg)
{
	for (;;)
		pause();
}

static void *
exit_seven(void *arg)
{
	usleep(100000);
	exit(7);
}

static void *
do_exec(void *arg)
{
	usleep(100000);
	execl("/bin/sh", "sh", "-c", "exit 5", (char *)NULL);
	_exit(99);
}

static int
child_status(pid_t pid, double limit, int *st)
{
	double t0 = now();

	while (now() - t0 < limit) {
		pid_t r = waitpid(pid, st, WNOHANG);
		if (r == pid)
			return 1;
		usleep(10000);
	}
	kill(pid, SIGKILL);
	waitpid(pid, st, 0);
	return 0;
}

static int
nthreads(pid_t pid)
{
	int mib[6] = { CTL_KERN, KERN_PROC, KERN_PROC_PID |
	    KERN_PROC_SHOW_THREADS, pid, sizeof(struct kinfo_proc), 0 };
	struct kinfo_proc kp[64];
	size_t len = sizeof(kp);
	int n = 0;

	mib[5] = 64;
	if (sysctl(mib, 6, kp, &len, NULL, 0) == -1)
		return -1;
	for (size_t i = 0; i < len / sizeof(kp[0]); i++)
		if (kp[i].p_tid != -1)
			n++;
	return n;
}

static void *
add_one(void *arg)
{
	(*(int *)arg)++;
	return NULL;
}

static void
t_exit_exec_fork(void)
{
	pthread_t t;
	pid_t pid;
	int st = 0, done;

	/* exit() from a non-main thread while others spin and sleep */
	if ((pid = fork()) == 0) {
		pthread_create(&t, NULL, spin_forever, NULL);
		pthread_create(&t, NULL, spin_forever, NULL);
		pthread_create(&t, NULL, sleep_forever, NULL);
		pthread_create(&t, NULL, exit_seven, NULL);
		spin_forever(NULL);
	}
	done = child_status(pid, 5, &st);
	result("exit_thread", done && WIFEXITED(st) && WEXITSTATUS(st) == 7,
	    "done %d status %#x", done, st);

	/* execve() from a non-main thread */
	if ((pid = fork()) == 0) {
		pthread_create(&t, NULL, spin_forever, NULL);
		pthread_create(&t, NULL, sleep_forever, NULL);
		pthread_create(&t, NULL, do_exec, NULL);
		sleep_forever(NULL);
	}
	done = child_status(pid, 10, &st);
	result("exec_thread", done && WIFEXITED(st) && WEXITSTATUS(st) == 5,
	    "done %d status %#x", done, st);

	/* fork() in a threaded process: the child has one thread */
	pthread_create(&t, NULL, sleep_forever, NULL);
	pthread_create(&t, NULL, sleep_forever, NULL);
	if ((pid = fork()) == 0) {
		int n = nthreads(getpid()), x = 0;
		pthread_t c;
		if (pthread_create(&c, NULL, add_one, &x) != 0 ||
		    pthread_join(c, NULL) != 0 || x != 1)
			_exit(100);
		_exit(n);
	}
	done = child_status(pid, 5, &st);
	result("fork_threaded", done && WIFEXITED(st) && WEXITSTATUS(st) == 1,
	    "child saw %d thread(s), parent has %d", WEXITSTATUS(st),
	    nthreads(getpid()));

	/* main thread pthread_exit()s; the process ends with the last one */
	if ((pid = fork()) == 0) {
		pthread_create(&t, NULL, exit_seven, NULL);
		pthread_exit(NULL);
	}
	done = child_status(pid, 5, &st);
	result("main_pthread_exit", done && WIFEXITED(st) &&
	    WEXITSTATUS(st) == 7, "status %#x", st);

	/* a signal that kills: every thread goes */
	if ((pid = fork()) == 0) {
		pthread_create(&t, NULL, spin_forever, NULL);
		pthread_create(&t, NULL, sleep_forever, NULL);
		sleep_forever(NULL);
	}
	usleep(200000);
	kill(pid, SIGTERM);
	done = child_status(pid, 5, &st);
	result("kill_threaded", done && WIFSIGNALED(st) &&
	    WTERMSIG(st) == SIGTERM, "status %#x", st);

	/* job control: stop and continue a threaded process */
	if ((pid = fork()) == 0) {
		pthread_create(&t, NULL, spin_forever, NULL);
		pthread_create(&t, NULL, sleep_forever, NULL);
		spin_forever(NULL);
	}
	usleep(200000);
	kill(pid, SIGSTOP);
	{
		pid_t r = waitpid(pid, &st, WUNTRACED);
		int stopped = r == pid && WIFSTOPPED(st);
		kill(pid, SIGCONT);
		kill(pid, SIGKILL);
		done = child_status(pid, 5, &st);
		result("stop_threaded", stopped && done && WIFSIGNALED(st),
		    "stopped %d killed %d", stopped, done);
	}
}

/* ---- futex timeouts ---- */

static void
t_futex(void)
{
	volatile uint32_t word = 1;
	struct timespec ts = { 0, 150000000 };
	pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
	pthread_cond_t c = PTHREAD_COND_INITIALIZER;
	double t0, el;
	int r, e;

	t0 = now();
	r = futex(&word, FUTEX_WAIT_PRIVATE, 1, &ts, NULL);
	e = errno;
	el = now() - t0;
	result("futex_timeout", r == -1 && e == ETIMEDOUT && el > 0.12 &&
	    el < 1.0, "r %d errno %d after %.3fs", r, e, el);

	t0 = now();
	r = futex(&word, FUTEX_WAIT_PRIVATE, 2, &ts, NULL);
	e = errno;
	result("futex_eagain", r == -1 && e == EAGAIN && now() - t0 < 0.1,
	    "r %d errno %d", r, e);

	clock_gettime(CLOCK_REALTIME, &ts);
	ts.tv_nsec += 200000000;
	if (ts.tv_nsec >= 1000000000) {
		ts.tv_sec++;
		ts.tv_nsec -= 1000000000;
	}
	t0 = now();
	pthread_mutex_lock(&m);
	r = pthread_cond_timedwait(&c, &m, &ts);
	pthread_mutex_unlock(&m);
	el = now() - t0;
	result("cond_timedwait", r == ETIMEDOUT && el > 0.15 && el < 1.0,
	    "r %d after %.3fs", r, el);
}

int
main(int argc, char **argv)
{
	static const struct {
		const char *name;
		void (*fn)(void);
	} tests[] = {
		{ "create", t_create }, { "mutex", t_mutex },
		{ "smp", t_smp }, { "signals", t_signals },
		{ "exit", t_exit_exec_fork }, { "futex", t_futex },
	};
	int n = sizeof(tests) / sizeof(tests[0]);

	setvbuf(stdout, NULL, _IOLBF, 0);
	for (int i = 0; i < n; i++) {
		int run = argc < 2;
		for (int j = 1; j < argc; j++)
			if (strcmp(argv[j], tests[i].name) == 0)
				run = 1;
		if (run)
			tests[i].fn();
	}
	printf("thrtest: %s (%d failed)\n", failures ? "FAIL" : "PASS",
	    failures);
	return failures != 0;
}
