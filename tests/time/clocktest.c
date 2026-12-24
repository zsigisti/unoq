/*
 * adjtime(2), adjfreq(2), settimeofday(2): the wall clock against the
 * uptime clock, which nothing steers.  Leaves the clock where it was, give
 * or take some ms.  Run as root, without ntpd.  MIT license, see LICENSE.
 */
#include <sys/time.h>
#include <sys/wait.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

static int passed, failed;
static volatile int stop, back;

static void
check(int ok, const char *what, double got)
{
	printf("%s %s (%.3f)\n", ok ? "ok  " : "FAIL", what, got);
	ok ? passed++ : failed++;
}

static int64_t
rd(clockid_t c)
{
	struct timespec t;

	clock_gettime(c, &t);
	return t.tv_sec * 1000000000LL + t.tv_nsec;
}

/* the same from the kernel: clock_gettime() itself makes no system call */
static int64_t
krd(clockid_t c)
{
	struct timespec t;
	register long x0 __asm("x0") = c;
	register void *x1 __asm("x1") = &t;
	register long x8 __asm("x8") = 87;	/* SYS_clock_gettime */

	__asm volatile("svc 0; dsb nsh; isb" : "+r" (x0) : "r" (x1), "r" (x8) :
	    "memory", "cc");
	return t.tv_sec * 1000000000LL + t.tv_nsec;
}

/* wall minus uptime, ns; the closest pair out of a few */
static int64_t
off(void)
{
	int64_t best = INT64_MAX, r = 0;

	for (int i = 0; i < 50; i++) {
		int64_t a = rd(CLOCK_MONOTONIC), w = rd(CLOCK_REALTIME),
		    b = rd(CLOCK_MONOTONIC);

		if (b - a < best) {
			best = b - a;
			r = w - (a + b) / 2;
		}
	}
	return r;
}

static void *
reader(void *arg)
{
	int64_t last = 0, now;
	unsigned n = 0;

	(void)arg;
	while (!stop) {
		now = n++ & 1 ? krd(CLOCK_REALTIME) : rd(CLOCK_REALTIME);
		if (now < last)
			back++;
		last = now;
	}
	return NULL;
}

int
main(void)
{
	struct timeval d, o;
	pthread_t t[4];
	int64_t a, b, f, g, m0, m1;
	double ms;

	d = (struct timeval){ 0, 0 };
	check(adjtime(&d, NULL) == 0, "adjtime(0)", 0);
	f = 0;
	check(adjfreq(&f, NULL) == 0, "adjfreq(0)", 0);
	{
		int64_t last = 0, now, t0 = rd(CLOCK_MONOTONIC), k0;
		int bad = 0;

		for (int i = 0; i < 200000; i++, last = now)
			if ((now = i & 1 ? krd(CLOCK_MONOTONIC) :
			    rd(CLOCK_MONOTONIC)) < last)
				bad++;
		check(bad == 0, "library and kernel agree, times back", bad);
		t0 = krd(CLOCK_MONOTONIC);
		for (int i = 0; i < 100000; i++)
			rd(CLOCK_MONOTONIC);
		k0 = krd(CLOCK_MONOTONIC);
		for (int i = 0; i < 100000; i++)
			krd(CLOCK_MONOTONIC);
		printf("TIME clock_gettime %.0f ns, by system call %.0f ns\n",
		    (k0 - t0) / 1e5, (krd(CLOCK_MONOTONIC) - k0) / 1e5);
	}
	a = off(); sleep(2); b = off();
	check(llabs(b - a) < 20000, "left alone, us off in 2 s", (b - a) / 1e3);

	for (int i = 0; i < 4; i++)
		pthread_create(&t[i], NULL, reader, NULL);

	/* 12 ms take 2.4 s at 5 ms a second */
	d.tv_usec = 12000; a = off(); m0 = rd(CLOCK_MONOTONIC);
	adjtime(&d, NULL); sleep(1); b = off(); m1 = rd(CLOCK_MONOTONIC);
	ms = (b - a) / 1e6 / ((m1 - m0) / 1e9);
	check(ms > 4.5 && ms < 5.5, "forward, ms per s", ms);
	adjtime(NULL, &o);
	check(o.tv_sec == 0 && o.tv_usec > 5000 && o.tv_usec < 8500,
	    "left after 1 s, ms", o.tv_usec / 1e3);
	sleep(3); b = off();
	check(llabs(b - a - 12000000) < 60000, "all of it, ms", (b - a) / 1e6);

	d.tv_sec = -1; d.tv_usec = 1000000 - 12000; a = off();
	/* an update that came late overshoots by a few us, until the next */
	int r = adjtime(&d, &o);
	long us = o.tv_sec * 1000000L + o.tv_usec;
	check(r == 0 && labs(us) < 60, "nothing left, us", us);
	sleep(4); b = off();
	check(llabs(b - a + 12000000) < 60000, "backward, ms", (b - a) / 1e6);

	f = (int64_t)100000 << 32;	/* 100 ppm */
	check(adjfreq(&f, NULL) == 0, "adjfreq(100 ppm)", 0);
	adjfreq(NULL, &g);
	check(llabs(g - f) < (1LL << 32), "reads back, ppm",
	    (double)g / 4294967296.0 / 1000);
	a = off(); m0 = rd(CLOCK_MONOTONIC); sleep(4);
	b = off(); m1 = rd(CLOCK_MONOTONIC);
	ms = (b - a) / ((m1 - m0) / 1e9) / 1e3;
	check(ms > 95 && ms < 105, "runs fast, ppm", ms);
	f = 0; adjfreq(&f, NULL);
	stop = 1;
	for (int i = 0; i < 4; i++)
		pthread_join(t[i], NULL);
	check(back == 0, "never went back, 4 threads", back);

	f = (int64_t)6000000 << 32;
	check(adjfreq(&f, NULL) == -1 && errno == EINVAL, "too much", 0);
	/* a busy machine may stop us before the call: what that costs is fine */
	m0 = rd(CLOCK_MONOTONIC);
	gettimeofday(&o, NULL); d = o; d.tv_sec += 1000;
	a = off(); settimeofday(&d, NULL); m1 = rd(CLOCK_MONOTONIC); b = off();
	check(b - a < 1000005000000LL && b - a > 999995000000LL - (m1 - m0),
	    "settimeofday, s", (b - a) / 1e9);
	gettimeofday(&d, NULL); d.tv_sec -= 1000; settimeofday(&d, NULL);
	if (fork() == 0) {
		setuid(32767); d.tv_sec = 0; f = 0;
		_exit(!(adjtime(&d, NULL) == -1 && errno == EPERM &&
		    adjfreq(&f, NULL) == -1 && errno == EPERM));
	}
	int st = 1;
	wait(&st);
	check(st == 0, "root only", st);
	printf("clocktest: %d passed, %d failed\n", passed, failed);
	return failed != 0;
}
