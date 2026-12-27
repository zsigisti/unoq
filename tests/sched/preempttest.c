/*
 * preempttest: how long does a woken thread wait while every CPU is busy
 * inside the kernel?
 *
 *	preempttest [seconds]		measure with kernel preemption off and on
 *	preempttest off|on|stress	set it (root; kern.1007)
 *
 * One process per CPU reads /dev/zero, 32 MB with one call: no return to
 * user mode for tens of milliseconds.  Another one sleeps 2 ms at a time and
 * measures how late it wakes.
 */
#include <sys/types.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <err.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "../../sys/sys/unoq_sysctl.h"

#define CHUNK	(32UL << 20)
#define MAXN	10000

static int failed;

static struct kpreemptinfo
mode(int new)
{
	int mib[2] = { CTL_KERN, KERN_KPREEMPT };
	struct kpreemptinfo kp;
	size_t len = sizeof(kp);

	if (sysctl(mib, 2, &kp, &len, new < 0 ? NULL : &new,
	    new < 0 ? 0 : sizeof(new)) == -1)
		err(1, "kern.1007");
	return kp;
}

static double
now(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1e6 + t.tv_nsec / 1e3;
}

static void
hog(void)
{
	int fd = open("/dev/zero", O_RDONLY);
	char *b = mmap(NULL, CHUNK, PROT_READ | PROT_WRITE,
	    MAP_PRIVATE | MAP_ANON, -1, 0);

	if (fd == -1 || b == MAP_FAILED)
		err(1, "hog");
	for (;;)
		if (read(fd, b, CHUNK) != (ssize_t)CHUNK)
			errx(1, "short read of /dev/zero");
}

static int
cmp(const void *a, const void *b)
{
	double x = *(const double *)a, y = *(const double *)b;

	return x < y ? -1 : x > y;
}

/* returns the 99th percentile of how late 2 ms sleeps end, in us */
static double
measure(const char *what, int secs)
{
	static double late[MAXN];
	struct timespec ts = { 0, 2000000 };
	double end = now() + secs * 1e6, t;
	uint64_t before = mode(-1).kp_count;
	int n = 0;

	while (n < MAXN && (t = now()) < end) {
		nanosleep(&ts, NULL);
		late[n++] = now() - t - 2000;
	}
	qsort(late, n, sizeof(late[0]), cmp);
	printf("%-4s %5d sleeps of 2 ms, late by median %7.1f us, p99 %8.1f, "
	    "max %8.1f; %llu preemptions in the kernel\n", what, n,
	    late[n / 2], late[n * 99 / 100], late[n - 1],
	    (unsigned long long)(mode(-1).kp_count - before));
	return late[n * 99 / 100];
}

int
main(int argc, char **argv)
{
	int secs = argc > 1 ? atoi(argv[1]) : 5, old, ncpu = 4;
	pid_t pid[16];
	double on;

	setvbuf(stdout, NULL, _IOLBF, 0);
	if (argc > 1 && secs == 0) {
		mode(!strcmp(argv[1], "on") ? 1 : !strcmp(argv[1], "stress") ?
		    2 : 0);
		printf("kernel preemption: %d (%llu so far, %llu went on on "
		    "another CPU)\n", (int)mode(-1).kp_mode,
		    (unsigned long long)mode(-1).kp_count,
		    (unsigned long long)mode(-1).kp_moved);
		return 0;
	}
	old = mode(-1).kp_mode;
	for (int i = 0; i < ncpu; i++) {
		if ((pid[i] = fork()) == -1)
			err(1, "fork");
		if (pid[i] == 0)
			hog();
	}
	sleep(1);
	mode(0);
	measure("off", secs);
	mode(1);
	on = measure("on", secs);
	mode(old);
	for (int i = 0; i < ncpu; i++) {
		kill(pid[i], SIGKILL);
		waitpid(pid[i], NULL, 0);
	}
	if (on >= 1000)
		failed++;
	printf("%s with it on, 99 %% are less than 1 ms late\n",
	    failed ? "FAIL" : "PASS");
	printf("preempttest: %d failed\n", failed);
	return failed != 0;
}
