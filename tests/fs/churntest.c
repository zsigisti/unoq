/*
 * churntest: create + write 4K + close + unlink, over and over, on one
 * file system.  FFS hands the freed block straight back, so the buffer
 * cache sees the same block discarded and reused every cycle.  Each
 * round must cost about what the first did: dead buffers left in the
 * cache's hash and tree made every cycle slower than the last (2000
 * cycles took create/4K/unlink from 60 to 1000 us, until reboot).
 *
 *   churntest [dir] [rounds] [cycles per round]
 */
#include <err.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static long long
now(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000000000LL + t.tv_nsec;
}

static int
cmp(const void *a, const void *b)
{
	long long x = *(const long long *)a, y = *(const long long *)b;

	return x < y ? -1 : x > y;
}

int
main(int argc, char **argv)
{
	const char *dir = argc > 1 ? argv[1] : "/home";
	int rounds = argc > 2 ? atoi(argv[2]) : 8;
	int n = argc > 3 ? atoi(argv[3]) : 500;
	long long *t, first = 0, last = 0;
	char buf[4096], path[256];

	if (rounds < 2 || n < 10)
		errx(2, "usage: churntest [dir] [rounds>=2] [cycles>=10]");
	if ((t = calloc(n, sizeof(*t))) == NULL)
		err(1, "calloc");
	memset(buf, 'x', sizeof(buf));
	setvbuf(stdout, NULL, _IOLBF, 0);
	for (int r = 0; r < rounds; r++) {
		for (int i = 0; i < n; i++) {
			snprintf(path, sizeof(path), "%s/churn.%d", dir, i);
			long long a = now();
			int fd = open(path, O_CREAT | O_WRONLY | O_TRUNC, 0644);
			if (fd < 0)
				err(1, "%s", path);
			if (write(fd, buf, sizeof(buf)) != sizeof(buf))
				err(1, "write");
			close(fd);
			if (unlink(path) != 0)
				err(1, "unlink");
			t[i] = now() - a;
		}
		qsort(t, n, sizeof(*t), cmp);
		printf("round %d: p50 %.1f us\n", r + 1, t[n / 2] / 1e3);
		if (r == 0)
			first = t[n / 2];
		last = t[n / 2];
	}
	/* 2x and 50 us of slack: disk noise, not a trend (it grew 10x) */
	if (last > 2 * first && last - first > 50000) {
		printf("FAIL churn: p50 %.1f -> %.1f us over %d cycles\n",
		    first / 1e3, last / 1e3, rounds * n);
		return 1;
	}
	printf("PASS churn: p50 %.1f -> %.1f us over %d cycles\n",
	    first / 1e3, last / 1e3, rounds * n);
	return 0;
}
