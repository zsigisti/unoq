/*
 * schedtest: how well the scheduler multitasks.  Prints one line per
 * measurement and PASS/FAIL lines; "schedtest -i" only prints numbers.
 *
 *   latency   a thread sleeping 2 ms at a time, while 2 CPU hogs per CPU
 *             run: how late does it wake up?  (an editor or shell under
 *             a parallel build)
 *   pingpong  1-byte round trips over two pipes between two processes,
 *             same load
 *   fair      2 equal hogs per CPU for a while: CPU time min/max
 *   nice      hogs at nice 0 and nice 10, one each per CPU: share of the
 *             niced ones
 *   scale     fixed work split over 1, 2, ... ncpu processes: speedup
 *   loadavg   the 1-minute load average under 2 hogs per CPU
 *
 * usage: schedtest [-i] [-t secs] [test ...]
 */
#include <sys/types.h>
#include <sys/resource.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <err.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int npass, nfail, info;
static int ncpu = 1, secs = 4;

#define CHECK(name, cond, ...) do {					\
	if (info) break;						\
	if (cond) { npass++; printf("PASS %s\n", name); }		\
	else { nfail++; printf("FAIL %s: ", name); printf(__VA_ARGS__);	\
	    printf("\n"); }						\
} while (0)

static uint64_t
now_us(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

static volatile uint64_t sink;

static void
spin(uint64_t n)
{
	uint64_t x = sink;

	for (uint64_t i = 0; i < n; i++)
		x = x * 6364136223846793005ULL + 1442695040888963407ULL;
	sink = x;
}

/* n CPU hogs at the given nice; returns their pids in pids[] */
static void
hogs(pid_t *pids, int n, int nice)
{
	for (int i = 0; i < n; i++) {
		pid_t pid = fork();
		if (pid == -1)
			err(1, "fork");
		if (pid == 0) {
			if (nice)
				setpriority(PRIO_PROCESS, 0, nice);
			for (;;)
				spin(1 << 20);
		}
		pids[i] = pid;
	}
}

/* stop hogs, return each one's CPU time in ms */
static void
reap(pid_t *pids, int n, long *ms)
{
	for (int i = 0; i < n; i++)
		kill(pids[i], SIGKILL);
	for (int i = 0; i < n; i++) {
		struct rusage ru;
		int st;

		memset(&ru, 0, sizeof(ru));
		if (wait4(pids[i], &st, 0, &ru) == -1)
			err(1, "wait4");
		if (ms)
			ms[i] = (ru.ru_utime.tv_sec + ru.ru_stime.tv_sec) * 1000 +
			    (ru.ru_utime.tv_usec + ru.ru_stime.tv_usec) / 1000;
	}
}

static int
cmpu64(const void *a, const void *b)
{
	uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;

	return x < y ? -1 : x > y;
}

static void
pct(uint64_t *v, int n, uint64_t *p50, uint64_t *p99, uint64_t *max)
{
	qsort(v, n, sizeof(*v), cmpu64);
	*p50 = v[n / 2];
	*p99 = v[(n * 99) / 100];
	*max = v[n - 1];
}

static void
t_latency(void)
{
	enum { N = 300 };
	static uint64_t late[N];
	pid_t h[64];
	int nh = 2 * ncpu;
	uint64_t p50, p99, max;

	hogs(h, nh, 0);
	usleep(200000);
	for (int i = 0; i < N; i++) {
		uint64_t t = now_us();
		struct timespec ts = { 0, 2000000 };
		nanosleep(&ts, NULL);
		uint64_t d = now_us() - t;
		late[i] = d > 2000 ? d - 2000 : 0;
	}
	reap(h, nh, NULL);
	pct(late, N, &p50, &p99, &max);
	printf("latency: 2 ms sleeps, %d hogs: late by median %llu us, "
	    "p99 %llu us, max %llu us\n", nh, (unsigned long long)p50,
	    (unsigned long long)p99, (unsigned long long)max);
	CHECK("latency p99 < 25 ms", p99 < 25000, "p99 %llu us",
	    (unsigned long long)p99);
}

static void
t_pingpong(void)
{
	enum { N = 300 };
	static uint64_t rt[N];
	int a[2], b[2];
	pid_t h[64], echo;
	int nh = 2 * ncpu;
	uint64_t p50, p99, max;
	char c = 'x';

	if (pipe(a) == -1 || pipe(b) == -1)
		err(1, "pipe");
	if ((echo = fork()) == 0) {
		close(a[1]);	/* or read never sees EOF */
		close(b[0]);
		while (read(a[0], &c, 1) == 1)
			if (write(b[1], &c, 1) != 1)
				break;
		_exit(0);
	}
	close(a[0]);
	close(b[1]);
	hogs(h, nh, 0);
	usleep(200000);
	for (int i = 0; i < N; i++) {
		uint64_t t = now_us();
		if (write(a[1], &c, 1) != 1 || read(b[0], &c, 1) != 1)
			err(1, "pingpong");
		rt[i] = now_us() - t;
		usleep(1000);		/* like keystrokes: think, then ask */
	}
	reap(h, nh, NULL);
	close(a[1]);
	waitpid(echo, NULL, 0);
	close(b[0]);
	pct(rt, N, &p50, &p99, &max);
	printf("pingpong: pipe round trip, %d hogs: median %llu us, "
	    "p99 %llu us, max %llu us\n", nh, (unsigned long long)p50,
	    (unsigned long long)p99, (unsigned long long)max);
	CHECK("pingpong p99 < 25 ms", p99 < 25000, "p99 %llu us",
	    (unsigned long long)p99);
}

static void
t_fair(void)
{
	pid_t h[64];
	long ms[64], lo = -1, hi = 0;
	int nh = 2 * ncpu;

	hogs(h, nh, 0);
	sleep(secs);
	reap(h, nh, ms);
	for (int i = 0; i < nh; i++) {
		if (lo < 0 || ms[i] < lo)
			lo = ms[i];
		if (ms[i] > hi)
			hi = ms[i];
	}
	printf("fair: %d equal hogs, %d s: CPU min %ld ms, max %ld ms "
	    "(ideal %d ms each)\n", nh, secs, lo, hi, secs * 1000 / 2);
	CHECK("fair min/max >= 0.75", hi > 0 && lo * 4 >= hi * 3,
	    "min %ld max %ld", lo, hi);
}

static void
t_nice(void)
{
	pid_t h0[32], h10[32];
	long ms0[32], ms10[32], s0 = 0, s10 = 0;

	hogs(h0, ncpu, 0);
	hogs(h10, ncpu, 10);
	sleep(secs);
	reap(h0, ncpu, ms0);
	reap(h10, ncpu, ms10);
	for (int i = 0; i < ncpu; i++) {
		s0 += ms0[i];
		s10 += ms10[i];
	}
	printf("nice: %d hogs at nice 0 got %ld ms, %d at nice 10 got %ld ms "
	    "(niced share %ld%%)\n", ncpu, s0, ncpu, s10,
	    s0 + s10 ? s10 * 100 / (s0 + s10) : 0);
	CHECK("nice 10 gets < 35% of the CPU", s10 * 100 < (s0 + s10) * 35,
	    "%ld vs %ld ms", s10, s0);
	CHECK("nice 10 still runs", s10 > 0, "starved");
}

static void
t_scale(void)
{
	uint64_t work = 1ULL << 27, t1 = 0;
	int last = 0;

	for (int k = 1; k <= ncpu; k *= 2) {
		uint64_t t = now_us();
		pid_t pids[64];
		for (int i = 0; i < k; i++)
			if ((pids[i] = fork()) == 0) {
				spin(work / k);
				_exit(0);
			}
		for (int i = 0; i < k; i++)
			waitpid(pids[i], NULL, 0);
		t = now_us() - t;
		if (k == 1)
			t1 = t;
		last = (int)(t1 * 100 / t);
		printf("scale: %d procs: %llu ms, speedup %d.%02d\n", k,
		    (unsigned long long)t / 1000, last / 100, last % 100);
		if (k * 2 > ncpu && k != ncpu)
			k = ncpu / 2;	/* end on ncpu */
	}
	CHECK("scale speedup >= 0.8 * ncpu", last >= ncpu * 80,
	    "speedup %d.%02d on %d CPUs", last / 100, last % 100, ncpu);
}

static void
t_loadavg(void)
{
	pid_t h[64];
	int nh = 2 * ncpu;
	double la[3] = { 0, 0, 0 };

	hogs(h, nh, 0);
	sleep(secs * 2);
	getloadavg(la, 3);
	reap(h, nh, NULL);
	printf("loadavg: %d hogs for %d s: %.2f %.2f %.2f\n", nh, secs * 2,
	    la[0], la[1], la[2]);
	CHECK("loadavg rises with load", la[0] > 0.5, "%.2f", la[0]);
}

static const struct {
	const char *name;
	void (*fn)(void);
} tests[] = {
	{ "latency", t_latency }, { "pingpong", t_pingpong },
	{ "fair", t_fair }, { "nice", t_nice }, { "scale", t_scale },
	{ "loadavg", t_loadavg },
};

int
main(int argc, char *argv[])
{
	int ch, mib[2] = { CTL_HW, HW_NCPUONLINE };
	size_t len = sizeof(ncpu);

	while ((ch = getopt(argc, argv, "it:")) != -1)
		switch (ch) {
		case 'i': info = 1; break;
		case 't': secs = atoi(optarg); break;
		default:
			fprintf(stderr, "usage: schedtest [-i] [-t secs] "
			    "[test ...]\n");
			return 2;
		}
	argc -= optind;
	argv += optind;
	if (sysctl(mib, 2, &ncpu, &len, NULL, 0) == -1 || ncpu < 1) {
		mib[1] = HW_NCPU;
		len = sizeof(ncpu);
		if (sysctl(mib, 2, &ncpu, &len, NULL, 0) == -1 || ncpu < 1)
			ncpu = 1;
	}
	if (ncpu > 16)
		ncpu = 16;
	setvbuf(stdout, NULL, _IOLBF, 0);
	printf("schedtest: %d CPUs\n", ncpu);
	for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
		int run = argc == 0;
		for (int j = 0; j < argc; j++)
			if (strcmp(argv[j], tests[i].name) == 0)
				run = 1;
		if (run)
			tests[i].fn();
	}
	if (!info)
		printf("schedtest: %d passed, %d failed\n", npass, nfail);
	return nfail != 0;
}
