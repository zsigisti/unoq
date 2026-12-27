/*
 * idletest: what the CPUs do while nothing runs.
 *
 *	idletest on|off		cores may lose their power while idle (root)
 *	idletest stress [s]	off and on again as often as possible (default
 *				30 s), with work to check each time
 *	idletest [seconds]	how often and how long they did (default 5),
 *				and whether everything still wakes on time
 */
#include <sys/types.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "../../sys/sys/unoq_sysctl.h"

#define MAXCPU	8
#define ROUNDS	40

static int fails;

static double
now(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

static int
deep(struct deepidle *d)
{
	int mib[2] = { CTL_KERN, KERN_DEEPIDLE };
	size_t len = MAXCPU * sizeof(*d);

	memset(d, 0, len);
	return sysctl(mib, 2, d, &len, NULL, 0) == -1 ? -1 :
	    (int)(len / sizeof(*d));
}

static void
check(const char *what, double mid, double worst, double limit)
{
	int bad = worst > limit;

	printf("%s %s: median %.3f ms, worst %.3f ms\n", bad ? "FAIL" : "PASS",
	    what, mid, worst);
	fails += bad;
}

static int
cmp(const void *a, const void *b)
{
	double x = *(const double *)a, y = *(const double *)b;

	return x < y ? -1 : x > y;
}

/* another thread, asleep long enough for its CPU to go deep, is woken */
static int pp[2];
static volatile double sent, got[ROUNDS];

static void *
reader(void *arg)
{
	char c;

	for (int i = 0; i < ROUNDS; i++) {
		if (read(pp[0], &c, 1) != 1)
			break;
		got[i] = now() - sent;
	}
	return NULL;
}

/*
 * All CPUs sleep until they are off, then all work at once: floating point
 * with a known result, and a page that was replaced at the same address
 * while they were off, which a CPU with an old TLB entry would not see.
 */
#define NTHR	4
static pthread_mutex_t mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t go = PTHREAD_COND_INITIALIZER;
static pthread_cond_t done = PTHREAD_COND_INITIALIZER;
static int round_no, busy, stop;
static volatile int *page;
static unsigned long badfp, badpage;

static double
work(int seed)
{
	double a[8], s = 0;

	for (int i = 0; i < 8; i++)
		a[i] = seed + i * 0.5;
	for (int n = 0; n < 4000; n++)
		for (int i = 0; i < 8; i++)
			a[i] = a[i] * 1.0000001 + 0.25;
	for (int i = 0; i < 8; i++)
		s += a[i];
	return s;
}

static void *
worker(void *arg)
{
	double want = work(7);
	int seen = 0;

	for (;;) {
		pthread_mutex_lock(&mtx);
		while (round_no == seen && !stop)
			pthread_cond_wait(&go, &mtx);
		seen = round_no;
		pthread_mutex_unlock(&mtx);
		if (stop)
			return NULL;
		int pageno = *page;
		double r = work(7);
		pthread_mutex_lock(&mtx);
		badpage += pageno != seen;
		badfp += r != want;
		if (--busy == 0)
			pthread_cond_signal(&done);
		pthread_mutex_unlock(&mtx);
	}
}

static int
stress(int sec)
{
	struct deepidle a[MAXCPU], b[MAXCPU];
	pthread_t t[NTHR];
	double end = now() + sec * 1e3;
	int n = deep(a), rounds = 0;

	page = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON,
	    -1, 0);
	for (int i = 0; i < NTHR; i++)
		pthread_create(&t[i], NULL, worker, NULL);
	while (now() < end) {
		/* around the 5 ms after which a CPU goes deep */
		usleep(4500 + arc4random_uniform(2500));
		mmap((void *)page, 4096, PROT_READ | PROT_WRITE,
		    MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
		pthread_mutex_lock(&mtx);
		*page = ++round_no;
		busy = NTHR;
		pthread_cond_broadcast(&go);
		while (busy > 0)
			pthread_cond_wait(&done, &mtx);
		pthread_mutex_unlock(&mtx);
		rounds++;
	}
	pthread_mutex_lock(&mtx);
	stop = 1;
	pthread_cond_broadcast(&go);
	pthread_mutex_unlock(&mtx);
	for (int i = 0; i < NTHR; i++)
		pthread_join(t[i], NULL);
	deep(b);
	for (int i = 0; i < n; i++)
		printf("cpu%d: power off %llu times\n", i,
		    (unsigned long long)(b[i].di_count - a[i].di_count));
	printf("%s stress: %d rounds, %lu wrong results, %lu stale pages\n",
	    badfp || badpage ? "FAIL" : "PASS", rounds, badfp, badpage);
	return badfp || badpage;
}

int
main(int argc, char **argv)
{
	struct deepidle a[MAXCPU], b[MAXCPU];
	double late[ROUNDS], t0;
	int n, sec = argc > 1 ? atoi(argv[1]) : 5;
	pthread_t t;

	if (argc > 1 && (!strcmp(argv[1], "on") || !strcmp(argv[1], "off"))) {
		int mib[2] = { CTL_KERN, KERN_DEEPIDLE };
		int v = argv[1][1] == 'n';

		if (sysctl(mib, 2, NULL, NULL, &v, sizeof(v)) == -1) {
			perror("idletest");
			return 1;
		}
		return 0;
	}
	if (argc > 1 && !strcmp(argv[1], "stress"))
		return stress(argc > 2 ? atoi(argv[2]) : 30);
	if ((n = deep(a)) == -1) {
		perror("idletest");
		return 1;
	}
	t0 = now();
	sleep(sec);
	check("sleep", now() - t0 - sec * 1e3, now() - t0 - sec * 1e3, 20);
	t0 = now() - t0;
	deep(b);
	for (int i = 0; i < n; i++)
		printf("cpu%d: power off %llu times, %.1f %% of the time\n", i,
		    (unsigned long long)(b[i].di_count - a[i].di_count),
		    (b[i].di_ns - a[i].di_ns) / 1e4 / t0);

	/* 25 ms: the CPU goes deep, and somebody else keeps the deadline */
	for (int i = 0; i < ROUNDS; i++) {
		struct timespec ts = { 0, 25000000 };

		t0 = now();
		nanosleep(&ts, NULL);
		late[i] = now() - t0 - 25;
	}
	qsort(late, ROUNDS, sizeof(late[0]), cmp);
	check("25 ms sleeps end late by", late[ROUNDS / 2], late[ROUNDS - 1], 20);

	/* the waker stays busy, so the reader needs a CPU that is idle */
	pipe(pp);
	pthread_create(&t, NULL, reader, NULL);
	for (int i = 0; i < ROUNDS; i++) {
		usleep(25000);
		sent = now();
		write(pp[1], "x", 1);
		for (t0 = now(); now() - t0 < 3;)
			;
	}
	pthread_join(t, NULL);
	memcpy(late, (void *)got, sizeof(late));
	qsort(late, ROUNDS, sizeof(late[0]), cmp);
	check("a thread on another CPU wakes after", late[ROUNDS / 2],
	    late[ROUNDS - 1], 20);
	printf("idletest: %d failed\n", fails);
	return fails != 0;
}
