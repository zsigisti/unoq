/*
 * storetest: the buffer cache's merged reads and writes keep every byte.
 *
 *  1. cutting a file short whose data is still only in memory keeps the
 *     part that stays (fragments and whole blocks);
 *  2. processes write, check, truncate and delete files of all sizes
 *     while another one runs sync() all the time, so blocks are freed
 *     and reused while they are being written;
 *  3. files too big for a small cache read back right, in order and
 *     from random places.
 *
 *  4. a file growing a few bytes at a time keeps what it had, and what
 *     was never written reads as zeroes, not as somebody's deleted file.
 *
 *   storetest [dir] [seconds] [workers] [big file MiB]
 */
#include <sys/stat.h>
#include <sys/wait.h>
#include <err.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define CHUNK	65536
static int fails;

static void
fill(uint32_t *b, size_t len, uint32_t seed, off_t off)
{
	for (size_t i = 0; i < len / 4; i++)
		b[i] = (seed ^ (uint32_t)(off / 4 + i)) * 2654435761u;
}

static int
put(int fd, uint32_t seed, size_t size)
{
	static uint32_t b[CHUNK / 4];

	for (size_t o = 0; o < size; o += CHUNK) {
		size_t n = size - o < CHUNK ? size - o : CHUNK;
		fill(b, CHUNK, seed, o);
		if (pwrite(fd, b, n, o) != (ssize_t)n)
			return -1;
	}
	return 0;
}

/* 0 if [off, off + len) holds what put() wrote */
static int
check(int fd, uint32_t seed, off_t off, size_t len)
{
	static uint32_t b[CHUNK / 4], want[CHUNK / 4];

	for (size_t o = 0; o < len; o += CHUNK) {
		size_t n = len - o < CHUNK ? len - o : CHUNK;
		fill(want, CHUNK, seed, off + o);
		if (pread(fd, b, n, off + o) != (ssize_t)n ||
		    memcmp(b, want, n) != 0)
			return -1;
	}
	return 0;
}

static int
worker(const char *dir, int id, int secs)
{
	time_t end = time(NULL) + secs;
	char path[256];
	uint32_t x = 12345 + id * 7919, n = 0;

	while (time(NULL) < end) {
		int fd[4];
		size_t size[4];
		uint32_t seed[4];

		for (int i = 0; i < 4; i++) {
			x = x * 1103515245 + 12345;
			/* half small (fragments), half up to 1 MiB */
			size[i] = (x >> 8) % ((x & 0x10000) ? 16384 : 1 << 20) + 4;
			seed[i] = x;
			snprintf(path, sizeof(path), "%s/st%d.%d", dir, id, i);
			if ((fd[i] = open(path, O_RDWR | O_CREAT | O_TRUNC,
			    0600)) < 0 || put(fd[i], seed[i], size[i]) != 0) {
				warn("%s", path);
				return 1;
			}
		}
		for (int i = 0; i < 4; i++) {
			if (i & 1) {
				size[i] = size[i] / 2 + 1;
				if (ftruncate(fd[i], size[i]) != 0)
					return 1;
			}
			if (check(fd[i], seed[i], 0, size[i]) != 0) {
				printf("FAIL worker %d round %u file %d size "
				    "%zu: wrong data\n", id, n, i, size[i]);
				return 1;
			}
			close(fd[i]);
			snprintf(path, sizeof(path), "%s/st%d.%d", dir, id, i);
			unlink(path);
		}
		n++;
	}
	if (n < 3)
		printf("note: worker %d did only %u rounds\n", id, n);
	return 0;
}

/* leave 0xa5 all over the free fragments */
static int
litter(const char *dir)
{
	static char b[16384], path[256];
	int fd;

	memset(b, 0xa5, sizeof(b));
	for (int i = 0; i < 400; i++) {
		snprintf(path, sizeof(path), "%s/st.l%d", dir, i);
		if ((fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600)) < 0)
			return -1;
		if (write(fd, b, 2048 * (1 + i % 7)) < 0)
			return -1;
		close(fd);
	}
	sync();
	for (int i = 0; i < 400; i++) {
		snprintf(path, sizeof(path), "%s/st.l%d", dir, i);
		unlink(path);
	}
	sync();
	return 0;
}

static int
grow(const char *dir, int how)
{
	static char b[40000], w[40000], path[256];
	int bad = 0, fd;

	for (int i = 0; i < 60; i++) {
		size_t len = 0;

		memset(w, 0, sizeof(w));
		snprintf(path, sizeof(path), "%s/st.g", dir);
		unlink(path);
		if ((fd = open(path, O_RDWR | O_CREAT, 0600)) < 0)
			return 1;
		while (len < 30000) {
			size_t n = 100 + (len * 7 + i * 131) % 1500;

			memset(w + len, 'a' + i % 26, n);
			if (pwrite(fd, w + len, n, len) != (ssize_t)n)
				bad++;
			len += n;
			if (how == 1)		/* a hole */
				len += 1900 + i * 10;
			if (how == 2) {
				len += 1900 + i * 10;
				if (ftruncate(fd, len) != 0)
					bad++;
			}
			if (i % 8 == 7)
				fsync(fd);
			struct stat sb;
			if (fstat(fd, &sb) != 0 || pread(fd, b, sizeof(b), 0) !=
			    sb.st_size || memcmp(b, w, sb.st_size) != 0) {
				bad++;
				break;
			}
		}
		close(fd);
	}
	unlink(path);
	return bad;
}

int
main(int argc, char **argv)
{
	const char *dir = argc > 1 ? argv[1] : "/mnt";
	int secs = argc > 2 ? atoi(argv[2]) : 20;
	int nw = argc > 3 ? atoi(argv[3]) : 4, st, fd, bad = 0;
	size_t big = (size_t)(argc > 4 ? atoi(argv[4]) : 64) << 20;
	static const size_t cut[][2] = { { 10000, 5000 }, { 16384, 2048 },
	    { 7000, 1 }, { 40000, 34000 }, { 300000, 200001 },
	    { 1048576, 16384 } };
	char path[256];
	pid_t sp;

	setvbuf(stdout, NULL, _IOLBF, 0);
	snprintf(path, sizeof(path), "%s/st.cut", dir);
	for (size_t i = 0; i < sizeof(cut) / sizeof(cut[0]); i++) {
		unlink(path);
		if ((fd = open(path, O_RDWR | O_CREAT, 0600)) < 0)
			err(1, "%s", path);
		if (put(fd, 77 + i, cut[i][0]) || ftruncate(fd, cut[i][1]) ||
		    check(fd, 77 + i, 0, cut[i][1])) {
			printf("FAIL %zu bytes cut to %zu: wrong data\n",
			    cut[i][0], cut[i][1]);
			bad = 1;
		}
		close(fd);
	}
	unlink(path);
	printf("%s cut unsaved files short\n", bad ? "FAIL" : "PASS");
	fails += bad;

	bad = litter(dir) != 0;
	for (int how = 0; how < 3; how++) {
		static const char *const what[] = { "appending bit by bit",
		    "holes read as zeroes", "longer by ftruncate" };
		int n = grow(dir, how);

		printf("%s %s (%d files wrong)\n", n || bad ? "FAIL" : "PASS",
		    what[how], n);
		fails += n || bad;
	}

	if ((sp = fork()) == 0)
		for (;;) {
			sync();
			usleep(2000);
		}
	for (int i = 0; i < nw; i++)
		if (fork() == 0)
			_exit(worker(dir, i, secs));
	bad = 0;
	for (int i = 0; i < nw; i++) {
		if (wait(&st) < 0 || st != 0)
			bad = 1;
	}
	kill(sp, SIGKILL);
	waitpid(sp, &st, 0);
	printf("%s %d workers against sync\n", bad ? "FAIL" : "PASS", nw);
	fails += bad;

	bad = 0;
	snprintf(path, sizeof(path), "%s/st.big", dir);
	if ((fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600)) < 0 ||
	    put(fd, 99, big) || fsync(fd) || check(fd, 99, 0, big))
		bad = 1;
	for (uint32_t i = 0, x = 1; i < 2000 && !bad; i++) {
		x = x * 1103515245 + 12345;
		bad = check(fd, 99, (off_t)((x >> 4) % (big / 4 - 4096)) * 4,
		    4096) != 0;
	}
	close(fd);
	unlink(path);
	printf("%s %zu MiB file, in order and random\n", bad ? "FAIL" :
	    "PASS", big >> 20);
	fails += bad;
	printf("storetest: %d failed\n", fails);
	return fails != 0;
}
