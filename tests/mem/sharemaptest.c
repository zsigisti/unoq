/*
 * sharemaptest DIR [MB]: files mapped MAP_SHARED (sys/uvm/uvm_vnode.c).
 *
 *   1. two mappings of a file see each other's writes, r--, rw-, r-x
 *   2. read(2), write(2) and ftruncate(2) agree with a mapping
 *   3. what was written is in the file after munmap, msync, exit
 *   4. fork: parent and child share; a process-shared futex wakes
 *   5. the limits: EACCES to make a read-only file writable, SIGBUS past
 *      the end, writes to an unlinked file
 *   6. read(2) into, and write(2) from, a mapping of the same file
 *   7. MB of shared pages (more than memory: -m 256M in QEMU), written,
 *      and read back through a new mapping and read(2)
 *   8. processes writing one file through mappings, read(2) and write(2)
 */
#include <sys/types.h>
#include <sys/time.h>
#include <sys/futex.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <errno.h>
#include <fcntl.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define PG	4096
#define RW	(PROT_READ | PROT_WRITE)

static int fails;
static const char *dir;
static char path[256];

#define CHECK(name, cond, ...) do {					\
	if (cond)							\
		printf("PASS %s\n", name);				\
	else {								\
		printf("FAIL %s: ", name);				\
		printf(__VA_ARGS__);					\
		printf("\n");						\
		fails++;						\
	}								\
	fflush(stdout);							\
} while (0)

static int
newfile(size_t len)
{
	int fd;

	snprintf(path, sizeof(path), "%s/shmapXXXXXX", dir);
	if ((fd = mkstemp(path)) == -1 || ftruncate(fd, len) == -1) {
		perror(path);
		exit(1);
	}
	return fd;
}

static char *
map(int fd, size_t len, int prot)
{
	char *p = mmap(NULL, len, prot, MAP_SHARED, fd, 0);

	if (p == MAP_FAILED) {
		perror("mmap");
		exit(1);
	}
	return p;
}

static sigjmp_buf jb;

static void
onbus(int sig)
{
	siglongjmp(jb, sig);
}

static void
two_mappings(void)
{
	static const struct { int prot; const char *name; } v[] = {
		{ PROT_READ, "r-- mapping sees rw- writes" },
		{ RW, "rw- mapping sees rw- writes" },
		{ PROT_READ | PROT_EXEC, "r-x mapping sees rw- writes" },
	};

	for (int i = 0; i < 3; i++) {
		int fd = newfile(3 * PG), bad = 0;
		volatile char *a = map(fd, 3 * PG, v[i].prot);
		volatile char *b = map(fd, 3 * PG, RW);

		b[10] = 1;		/* before a's first touch */
		bad += a[10] != 1;
		b[11] = 2;
		bad += a[11] != 2;
		bad += a[PG + 5] != 0;	/* a first */
		b[PG + 5] = 3;
		bad += a[PG + 5] != 3;
		CHECK(v[i].name, bad == 0, "%d stale", bad);
		unlink(path);
		close(fd);
		munmap((void *)a, 3 * PG);
		munmap((void *)b, 3 * PG);
	}
	/* run code written through the other mapping, twice */
	{
		int fd = newfile(PG), r1, r2;
		uint32_t *w = (uint32_t *)map(fd, PG, RW);
		uint32_t *x = (uint32_t *)map(fd, PG, PROT_READ | PROT_EXEC);
		int (*fn)(void) = (int (*)(void))x;

		w[0] = 0x528000e0;	/* mov w0, #7 */
		w[1] = 0xd65f03c0;	/* ret */
		__builtin___clear_cache((char *)w, (char *)(w + 2));
		__builtin___clear_cache((char *)x, (char *)(x + 2));
		r1 = fn();
		w[0] = 0x52800100;	/* mov w0, #8 */
		__builtin___clear_cache((char *)w, (char *)(w + 2));
		__builtin___clear_cache((char *)x, (char *)(x + 2));
		r2 = fn();
		CHECK("code through a second mapping", r1 == 7 && r2 == 8,
		    "%d %d", r1, r2);
		r1 = pwrite(fd, "x", 1, 100);
		CHECK("... and its file can be written", r1 == 1,
		    "errno %d", errno);
		unlink(path);
		close(fd);
	}
}

static void
file_calls(void)
{
	int fd = newfile(0), bad = 0;
	char buf[3 * PG], ref[3 * PG];
	volatile char *m;

	for (int i = 0; i < 3 * PG; i++)
		ref[i] = (char)(i * 7 + i / PG);
	write(fd, ref, sizeof(ref));
	m = map(fd, 3 * PG, RW);
	for (int i = 0; i < 3 * PG; i++)
		bad += m[i] != ref[i];
	CHECK("the mapping is the file", bad == 0, "%d differ", bad);
	/* only the middle page changes */
	m[PG + 1] = ref[PG + 1] = 'A';
	m[2 * PG - 1] = ref[2 * PG - 1] = 'B';
	bad = pread(fd, buf, sizeof(buf), 0) != sizeof(buf) ||
	    memcmp(buf, ref, sizeof(buf)) != 0;
	CHECK("read(2) sees a mapping's writes", !bad, "differs");
	bad = pread(fd, buf, 2 * PG, PG / 2) != 2 * PG ||
	    memcmp(buf, ref + PG / 2, 2 * PG) != 0;
	CHECK("... at an odd offset", !bad, "differs");
	pwrite(fd, "hello", 5, PG - 2);
	memcpy(ref + PG - 2, "hello", 5);
	for (bad = 0, errno = 0; bad < 3 * PG && m[bad] == ref[bad];)
		bad++;
	CHECK("a mapping sees write(2)", bad == 3 * PG, "differs at %d", bad);
	{
		char *q = mmap(NULL, 3 * PG, RW, MAP_PRIVATE, fd, 0);

		bad = memcmp(q, ref, 3 * PG) != 0;
		q[0] = 'Z';
		bad += m[0] == 'Z';
		CHECK("a private mapping starts with them", !bad, "differs");
		munmap(q, 3 * PG);
	}
	ftruncate(fd, PG + 100);
	ftruncate(fd, 3 * PG);
	memset(ref + PG + 100, 0, 2 * PG - 100);
	for (bad = 0; bad < 3 * PG && m[bad] == ref[bad];)
		bad++;
	CHECK("cut and grown again: zeros", bad == 3 * PG, "differs at %d",
	    bad);
	bad = pread(fd, buf, sizeof(buf), 0) != sizeof(buf) ||
	    memcmp(buf, ref, sizeof(buf)) != 0;
	CHECK("... for read(2) too", !bad, "differs");
	/* append while mapped, and see it in a longer mapping */
	lseek(fd, 0, SEEK_END);
	write(fd, "tail", 4);
	{
		char *q = map(fd, 4 * PG, PROT_READ);

		CHECK("a file grown by write(2)",
		    memcmp(q + 3 * PG, "tail\0\0", 6) == 0, "differs");
		munmap(q, 4 * PG);
	}
	munmap((void *)m, 3 * PG);
	unlink(path);
	close(fd);
}

static int
file_has(const char *p, off_t off, const char *want)
{
	char buf[64];
	int fd = open(p, O_RDONLY), r;

	r = fd != -1 && pread(fd, buf, strlen(want), off) ==
	    (ssize_t)strlen(want) && memcmp(buf, want, strlen(want)) == 0;
	if (fd != -1)
		close(fd);
	return r;
}

static void
persistence(void)
{
	int fd = newfile(2 * PG), st, r;
	char *m = map(fd, 2 * PG, RW);
	struct stat a, b;

	memcpy(m + 5, "one", 3);
	r = msync(m, 2 * PG, MS_SYNC);
	CHECK("msync", r == 0 && file_has(path, 5, "one"), "%d errno %d", r,
	    errno);
	memcpy(m + PG, "two", 3);
	munmap(m, 2 * PG);
	close(fd);
	r = file_has(path, PG, "two");
	sleep(2);		/* the thread has written it by now */
	CHECK("after munmap", r && file_has(path, PG, "two"), "not there");
	if (fork() == 0) {
		fd = open(path, O_RDWR);
		m = map(fd, 2 * PG, RW);
		memcpy(m + PG + 9, "three", 5);
		_exit(0);
	}
	wait(&st);
	r = file_has(path, PG + 9, "three");
	sleep(2);
	CHECK("after exit", r && file_has(path, PG + 9, "three") &&
	    file_has(path, 5, "one"), "not there");
	/* looking is not writing */
	stat(path, &a);
	fd = open(path, O_RDWR);
	m = map(fd, 2 * PG, RW);
	st = m[0] + m[PG];
	msync(m, 2 * PG, MS_SYNC);
	munmap(m, 2 * PG);
	stat(path, &b);
	CHECK("reading leaves the file alone",
	    a.st_mtim.tv_sec == b.st_mtim.tv_sec &&
	    a.st_mtim.tv_nsec == b.st_mtim.tv_nsec, "mtime changed");
	CHECK("msync of a hole", msync(m, PG, MS_SYNC) == -1 &&
	    errno == ENOMEM, "errno %d", errno);
	close(fd);
	unlink(path);
}

static void
forked(void)
{
	int fd = newfile(2 * PG), st;
	volatile uint32_t *m = (uint32_t *)map(fd, 2 * PG, RW);
	pid_t pid;

	m[0] = 1;		/* one page there before the fork, one not */
	if ((pid = fork()) == 0) {
		struct timespec ts = { 10, 0 };
		int r;

		m[1024] = 5;
		r = m[0] == 1 ? 0 : 1;
		/* wait for the parent's change */
		while (r == 0 && m[1] == 0)
			if (futex((uint32_t *)&m[1], FUTEX_WAIT, 0, &ts,
			    NULL) != 0 && errno == ETIMEDOUT)
				r = 2;
		_exit(r);
	}
	usleep(300000);
	st = m[1024] == 5;
	CHECK("the child's write is the parent's", st, "%u", m[1024]);
	m[1] = 1;
	futex((uint32_t *)&m[1], FUTEX_WAKE, 1, NULL, NULL);
	waitpid(pid, &st, 0);
	CHECK("a futex in a shared file", st == 0, "status %#x", st);
	unlink(path);
	close(fd);
	munmap((void *)m, 2 * PG);
}

static void
limits(void)
{
	int fd = newfile(PG), rfd, r;
	char *m;
	volatile char c;

	rfd = open(path, O_RDONLY);
	m = map(rfd, PG, PROT_READ);
	r = mprotect(m, PG, RW);
	CHECK("a read-only file stays so", r == -1 && errno == EACCES,
	    "%d errno %d", r, errno);
	r = mmap(NULL, PG, RW, MAP_SHARED, rfd, 0) == MAP_FAILED;
	CHECK("... from the start", r && errno == EACCES, "errno %d", errno);
	munmap(m, PG);
	m = map(fd, 4 * PG, RW);
	signal(SIGBUS, onbus);
	signal(SIGSEGV, onbus);
	if ((r = sigsetjmp(jb, 1)) == 0)
		c = m[2 * PG];
	CHECK("past the end: SIGBUS", r == SIGBUS, "signal %d", r);
	signal(SIGBUS, SIG_DFL);
	signal(SIGSEGV, SIG_DFL);
	ftruncate(fd, 4 * PG);
	m[2 * PG] = 'x';
	c = m[2 * PG];
	CHECK("... until the file grows", c == 'x', "%d", c);
	unlink(path);
	m[3 * PG] = 'y';
	munmap(m, 4 * PG);
	r = pread(fd, (char *)&c, 1, 3 * PG);
	CHECK("a removed file", r == 1 && c == 'y', "%d %d", r, c);
	close(fd);
	close(rfd);
}

static void
self_io(void)
{
	int fd = newfile(64 * PG), bad = 0;
	char *m = map(fd, 64 * PG, RW);
	pid_t pid[4];
	int st;

	for (int i = 0; i < 64; i++)
		m[i * PG] = (char)i;
	/* many at once: a reader's fault against a writer's lock */
	for (int k = 0; k < 4; k++)
		if ((pid[k] = fork()) == 0) {
			char *n = map(fd, 64 * PG, RW);

			for (int i = 0; i < 400; i++) {
				int a = (i * 7 + k) % 32, b = 32 + (i + k) % 32;

				if (pread(fd, n + b * PG, PG, a * PG) != PG ||
				    pwrite(fd, n + a * PG, PG, a * PG) != PG)
					_exit(1);
			}
			_exit(0);
		}
	for (int k = 0; k < 4; k++) {
		waitpid(pid[k], &st, 0);
		bad += st != 0;
	}
	for (int i = 0; i < 32; i++)
		bad += m[i * PG] != (char)i;
	CHECK("read into and write from itself", bad == 0, "%d bad", bad);
	unlink(path);
	munmap(m, 64 * PG);
	close(fd);
}

static void
big(size_t mb)
{
	size_t npg = mb * 256, bad = 0;
	int fd = newfile(npg * PG);
	uint64_t *m = (uint64_t *)map(fd, npg * PG, RW), w[2];

	for (size_t i = 0; i < npg; i++)
		m[i * 512 + 3] = i * 31 + 7;
	for (size_t i = 0; i < npg; i++)
		bad += m[i * 512 + 3] != i * 31 + 7;
	CHECK("big: written and read", bad == 0, "%zu of %zu", bad, npg);
	munmap(m, npg * PG);
	bad = 0;
	for (size_t i = 0; i < npg; i++) {
		pread(fd, w, 16, i * PG + 16);
		bad += w[1] != i * 31 + 7;
	}
	CHECK("big: read(2)", bad == 0, "%zu of %zu", bad, npg);
	m = (uint64_t *)map(fd, npg * PG, PROT_READ);
	bad = 0;
	for (size_t i = 0; i < npg; i++)
		bad += m[i * 512 + 3] != i * 31 + 7;
	CHECK("big: a new mapping", bad == 0, "%zu of %zu", bad, npg);
	munmap(m, npg * PG);
	unlink(path);
	close(fd);
}

/* each process owns every 4th word and changes it in one of three ways */
static void
stress(void)
{
	enum { NP = 4, NW = 32 * PG / 4, ROUNDS = 40 };
	int fd = newfile(32 * PG), st, bad = 0;
	volatile uint32_t *m;

	for (int k = 0; k < NP; k++)
		if (fork() == 0) {
			volatile uint32_t *p = NULL;
			uint32_t v, g;
			int f = open(path, O_RDWR);

			srandom(k + 1);
			for (int r = 1; r <= ROUNDS; r++) {
				if (p == NULL)
					p = (uint32_t *)map(f, 32 * PG, RW);
				for (int i = k; i < NW; i += NP * 61) {
					v = r * 1000 + k;
					if (random() & 1)
						p[i] = v;
					else
						pwrite(f, &v, 4, i * 4);
					if (random() & 1)
						g = p[i];
					else
						pread(f, &g, 4, i * 4);
					if (g != v)
						_exit(1);
				}
				if (random() % 3 == 0) {
					munmap((void *)p, 32 * PG);
					p = NULL;
				} else if (random() % 5 == 0)
					fsync(f);
			}
			_exit(0);
		}
	for (int k = 0; k < NP; k++) {
		wait(&st);
		bad += st != 0;
	}
	m = (uint32_t *)map(fd, 32 * PG, PROT_READ);
	for (int k = 0; k < NP; k++)
		for (int i = k; i < NW; i += NP * 61)
			bad += m[i] != (uint32_t)(ROUNDS * 1000 + k);
	CHECK("four processes, one file", bad == 0, "%d bad", bad);
	munmap((void *)m, 32 * PG);
	unlink(path);
	close(fd);
}

int
main(int argc, char **argv)
{
	dir = argc > 1 ? argv[1] : "/tmp";
	two_mappings();
	file_calls();
	persistence();
	forked();
	limits();
	self_io();
	stress();
	if (argc > 2)
		big(atoi(argv[2]));
	printf("sharemaptest: %d failed\n", fails);
	return fails != 0;
}
