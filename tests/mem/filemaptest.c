/*
 * filemaptest DIR [MB]: file mappings larger than RAM, no swap needed.
 * The pagedaemon drops pages that still equal their file and reads them
 * back on the next touch; written pages must survive.  In QEMU:
 *   QEMU_EXTRA="-m 256M" with a scratch DISK, then in the guest:
 *   newfs /dev/rvd0c && mount /dev/vd0c /mnt && filemaptest /mnt 400
 *
 *   1. read-only private mapping, two sweeps, each page = the file
 *   2. writable private mapping: 16 pages written, a sweep over all,
 *      the written pages kept, the others = the file
 *   3. ETXTBSY: a running copy of a program can't be opened for writing
 *      or truncated; after it exits it can
 */
#include <sys/types.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define PG	4096

static int fails;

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

/* page i's expected first word: depends on i only */
static uint64_t
word(size_t i)
{
	return 0x9e3779b97f4a7c15ULL * (i + 1);
}

static int
make_file(const char *path, size_t npg)
{
	char *buf = malloc(PG * 64);
	int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);

	if (fd == -1 || buf == NULL)
		return -1;
	for (size_t i = 0; i < npg; i += 64) {
		size_t n = npg - i < 64 ? npg - i : 64;
		for (size_t j = 0; j < n; j++) {
			memset(buf + j * PG, (int)(i + j), PG);
			memcpy(buf + j * PG, &(uint64_t){ word(i + j) }, 8);
		}
		if (write(fd, buf, n * PG) != (ssize_t)(n * PG))
			return -1;
	}
	free(buf);
	fsync(fd);
	return fd;
}

/* first bad page of the mapping, or -1 */
static long
verify(const char *p, size_t npg, const char *skip)
{
	for (size_t i = 0; i < npg; i++) {
		if (skip && skip[i])
			continue;
		if (*(const uint64_t *)(p + i * PG) != word(i) ||
		    (unsigned char)p[i * PG + 100] != (unsigned char)i)
			return (long)i;
	}
	return -1;
}

int
main(int argc, char **argv)
{
	const char *dir = argc > 1 ? argv[1] : "/mnt";
	size_t mb = argc > 2 ? strtoul(argv[2], NULL, 0) : 400;
	size_t npg = mb * 256;
	char path[256], prog[256];
	long bad;

	setvbuf(stdout, NULL, _IONBF, 0);
	snprintf(path, sizeof(path), "%s/filemap.dat", dir);
	int fd = make_file(path, npg);
	CHECK("make file", fd != -1, "%s: %s", path, strerror(errno));
	if (fd == -1)
		return 1;

	/* 1 */
	char *p = mmap(NULL, npg * PG, PROT_READ, MAP_PRIVATE, fd, 0);
	CHECK("mmap read-only", p != MAP_FAILED, "%s", strerror(errno));
	if (p == MAP_FAILED)
		return 1;
	bad = verify(p, npg, NULL);
	CHECK("read-only sweep 1", bad < 0, "page %ld", bad);
	bad = verify(p, npg, NULL);
	CHECK("read-only sweep 2", bad < 0, "page %ld", bad);
	munmap(p, npg * PG);

	/* 2 */
	char *skip = calloc(npg, 1);
	p = mmap(NULL, npg * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
	CHECK("mmap private writable", p != MAP_FAILED, "%s", strerror(errno));
	if (p == MAP_FAILED)
		return 1;
	for (int k = 0; k < 16; k++) {
		size_t i = (size_t)k * (npg / 16);
		skip[i] = 1;
		memset(p + i * PG, 0x5a, 64);
	}
	bad = verify(p, npg, skip);
	CHECK("writable sweep, unwritten = file", bad < 0, "page %ld", bad);
	int kept = 1;
	for (int k = 0; k < 16; k++) {
		size_t i = (size_t)k * (npg / 16);
		for (int b = 0; b < 64; b++)
			if ((unsigned char)p[i * PG + b] != 0x5a)
				kept = 0;
	}
	CHECK("written pages kept", kept, "a written page lost its data");
	munmap(p, npg * PG);
	close(fd);
	unlink(path);

	/* 3 */
	snprintf(prog, sizeof(prog), "%s/sleepcopy", dir);
	int in = open("/bin/sleep", O_RDONLY), out;
	char buf[8192];
	ssize_t n;
	out = open(prog, O_WRONLY | O_CREAT | O_TRUNC, 0755);
	while (in != -1 && out != -1 && (n = read(in, buf, sizeof(buf))) > 0)
		write(out, buf, n);
	close(in);
	close(out);
	pid_t pid = fork();
	if (pid == 0) {
		execl(prog, "sleepcopy", "3", (char *)NULL);
		_exit(127);
	}
	sleep(1);
	int w = open(prog, O_WRONLY);
	CHECK("ETXTBSY: open for writing", w == -1 && errno == ETXTBSY,
	    "open gave %d errno %d", w, errno);
	if (w != -1)
		close(w);
	CHECK("ETXTBSY: truncate", truncate(prog, 0) == -1 && errno == ETXTBSY,
	    "errno %d", errno);
	int st;
	waitpid(pid, &st, 0);
	w = open(prog, O_WRONLY);
	CHECK("writable again after exit", w != -1, "errno %d", errno);
	if (w != -1)
		close(w);
	unlink(prog);

	printf("filemaptest: %d failed\n", fails);
	return fails != 0;
}
