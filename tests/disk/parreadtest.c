/*
 * parreadtest: many threads read small and large pieces of a disk at once
 * (which turns on overlapping reads where the disk has them) while others
 * write and fsync files, so it goes on and off all the time.  Every piece
 * read raw is compared with what one thread read alone before.
 *
 *   parreadtest /dev/rsd0a [dir to write in] [seconds] [threads]
 *
 * The device must not change meanwhile: a partition nobody writes to, or
 * one mounted read-only.
 */
#include <sys/types.h>
#include <err.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define SPAN	(64 << 20)
static uint8_t *ref;
static const char *dev, *dir;
static volatile int stop;
static int bad, changed;
static long reads, syncs;

static void *
reader(void *arg)
{
	uint32_t x = (uint32_t)(uintptr_t)arg * 7919 + 1;
	uint8_t *b = malloc(1 << 17), *again = malloc(1 << 17);
	int fd = open(dev, O_RDONLY);

	if (fd < 0)
		err(1, "%s", dev);
	while (!stop) {
		x = x * 1103515245 + 12345;
		size_t len = 4096 << ((x >> 8) % 100 < 80 ? 0 : (x >> 16) % 5);
		off_t at = (off_t)((x >> 4) % (SPAN / 4096 - 32)) * 4096;

		if (pread(fd, b, len, at) != (ssize_t)len ||
		    memcmp(b, ref + at, len) != 0) {
			/* the same once more: the disk changed, the read was right */
			int same = pread(fd, again, len, at) == (ssize_t)len &&
			    memcmp(b, again, len) == 0;

			printf("%s %zu bytes at %lld\n", same ?
			    "CHANGED on the disk:" : "FAIL", len, (long long)at);
			__atomic_add_fetch(same ? &changed : &bad, 1,
			    __ATOMIC_RELAXED);
		}
		__atomic_add_fetch(&reads, 1, __ATOMIC_RELAXED);
	}
	return NULL;
}

static void *
writer(void *arg)
{
	char path[256], b[8192], c[8192];

	snprintf(path, sizeof(path), "%s/prt%d", dir, (int)(uintptr_t)arg);
	int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);

	if (fd < 0)
		err(1, "%s", path);
	for (int n = 0; !stop; n++) {
		off_t at = (off_t)(n % 200) * sizeof(b);

		memset(b, n * 31 + (int)(uintptr_t)arg, sizeof(b));
		if (pwrite(fd, b, sizeof(b), at) != sizeof(b) || fsync(fd) ||
		    pread(fd, c, sizeof(c), at) != sizeof(c) ||
		    memcmp(b, c, sizeof(b)) != 0) {
			printf("FAIL write %d\n", n);
			__atomic_add_fetch(&bad, 1, __ATOMIC_RELAXED);
		}
		__atomic_add_fetch(&syncs, 1, __ATOMIC_RELAXED);
		usleep(20000);
	}
	unlink(path);
	return NULL;
}

int
main(int argc, char **argv)
{
	pthread_t t[34];
	int secs = argc > 3 ? atoi(argv[3]) : 10;
	int nr = argc > 4 ? atoi(argv[4]) : 8, n = 0, fd;

	if (argc < 2 || nr < 1 || nr > 32)
		errx(2, "usage: parreadtest device [dir] [seconds] [threads]");
	dev = argv[1];
	dir = argc > 2 && strcmp(argv[2], "-") != 0 ? argv[2] : NULL;
	ref = malloc(SPAN);
	if ((fd = open(dev, O_RDONLY)) < 0)
		err(1, "%s", dev);
	for (off_t o = 0; o < SPAN; o += 65536)
		if (pread(fd, ref + o, 65536, o) != 65536)
			err(1, "reading %s", dev);
	for (int i = 0; i < nr; i++)
		pthread_create(&t[n++], NULL, reader, (void *)(uintptr_t)i);
	for (int i = 0; i < 2 && dir != NULL; i++)
		pthread_create(&t[n++], NULL, writer, (void *)(uintptr_t)i);
	sleep(secs);
	stop = 1;
	for (int i = 0; i < n; i++)
		pthread_join(t[i], NULL);
	printf("parreadtest: %ld reads/s by %d threads, %ld fsyncs, "
	    "%d changed, %d failed\n", reads / secs, nr, syncs, changed, bad);
	return bad != 0 || changed != 0;
}
