/*
 * rwmix: how much reading and writing get in each other's way.
 *
 *   rwmix rawdev file [seconds [writes [bytes]]]
 *
 * Eight threads read 4 KiB at a time from all over rawdev while one writes
 * that many pieces of that size all over file (made if needed, 256 MiB) and
 * fsync()s, again and again.  Everything is counted over the same time.
 * Only reads from rawdev.  For what is stored, see storetest.
 */
#include <sys/types.h>
#include <sys/ioctl.h>
#include <sys/disklabel.h>
#include <sys/dkio.h>
#include <sys/stat.h>
#include <err.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define NREAD	8
#define RSIZE	4096
#define FSIZE	(256L << 20)

static volatile int counting, stop;
static unsigned long count[NREAD];
static uint64_t blocks;
static const char *dev;

static double
now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void *
reader(void *arg)
{
	int id = (int)(intptr_t)arg, fd;
	void *buf;

	if (posix_memalign(&buf, 4096, RSIZE) != 0 ||
	    (fd = open(dev, O_RDONLY)) == -1)
		err(1, "%s", dev);
	while (!stop) {
		off_t at = (off_t)(arc4random() % blocks) * RSIZE;

		if (pread(fd, buf, RSIZE, at) != RSIZE)
			err(1, "read %s at %lld", dev, (long long)at);
		if (counting)
			count[id]++;
	}
	close(fd);
	free(buf);
	return NULL;
}

int
main(int argc, char *argv[])
{
	int secs = argc > 3 ? atoi(argv[3]) : 3;
	int n = argc > 4 ? atoi(argv[4]) : 500;
	int size = argc > 5 ? atoi(argv[5]) : 4096;
	unsigned long reads = 0, writes = 0, syncs = 0;
	struct disklabel dl;
	pthread_t t[NREAD];
	struct stat st;
	double start, took, sync = 0;
	char *buf;
	int fd;

	if (argc < 3 || secs < 1 || n < 1 || size < 1 || size > 1 << 20) {
		fprintf(stderr, "usage: rwmix rawdev file "
		    "[seconds [writes [bytes]]]\n");
		return 2;
	}
	dev = argv[1];
	if ((fd = open(dev, O_RDONLY)) == -1 ||
	    ioctl(fd, DIOCGDINFO, &dl) == -1)
		err(1, "%s", dev);
	close(fd);
	blocks = DL_GETDSIZE(&dl) / (RSIZE / 512);
	if (blocks > UINT32_MAX)
		blocks = UINT32_MAX;
	if (blocks == 0)
		errx(1, "%s: too small", dev);

	if ((buf = calloc(1, 1 << 20)) == NULL)
		err(1, NULL);
	if ((fd = open(argv[2], O_RDWR | O_CREAT, 0600)) == -1 ||
	    fstat(fd, &st) == -1)
		err(1, "%s", argv[2]);
	for (off_t at = st.st_size & ~((1L << 20) - 1); at < FSIZE;
	    at += 1 << 20)
		if (pwrite(fd, buf, 1 << 20, at) != 1 << 20)
			err(1, "write %s", argv[2]);
	if (fsync(fd) == -1)
		err(1, "fsync");

	for (int i = 0; i < NREAD; i++)
		if (pthread_create(&t[i], NULL, reader,
		    (void *)(intptr_t)i) != 0)
			errx(1, "pthread_create");
	usleep(700000);
	counting = 1;
	start = now();
	while (now() - start < secs) {
		double s;

		for (int i = 0; i < n; i++) {
			arc4random_buf(buf, size < 16 ? size : 16);
			if (pwrite(fd, buf, size, (off_t)(arc4random() %
			    (FSIZE / size)) * size) != size)
				err(1, "write %s", argv[2]);
		}
		s = now();
		if (fsync(fd) == -1)
			err(1, "fsync");
		sync += now() - s;
		writes += n;
		syncs++;
	}
	counting = 0;
	took = now() - start;
	stop = 1;
	for (int i = 0; i < NREAD; i++) {
		pthread_join(t[i], NULL);
		reads += count[i];
	}
	printf("rwmix: %d x %d + fsync: %.0f reads/s, %.0f writes/s, "
	    "fsync %.1f ms\n", n, size, reads / took, writes / took,
	    sync * 1e3 / syncs);
	return 0;
}
