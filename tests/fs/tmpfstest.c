/*
 * tmpfstest DIR: files of a tmpfs, past the first 2 MB (where their page
 * table changes shape), past 1 GB (a write there used to panic the kernel),
 * and until memory is full (so did that).
 */
#include <sys/types.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define MB	(1024 * 1024LL)

static int passed, failed;
static char buf[MB], got[MB];

#define CHECK(name, cond) do {						\
	int _e = errno;							\
	if (cond) {							\
		printf("PASS %s\n", name);				\
		passed++;						\
	} else {							\
		printf("FAIL %s (errno %d)\n", name, _e);		\
		failed++;						\
	}								\
	fflush(stdout);							\
} while (0)

static void
fill(int mb)
{
	for (size_t i = 0; i < sizeof(buf) / 4; i++)
		((unsigned *)buf)[i] = (unsigned)i * 2654435761u + mb;
}

static int
zeros(int fd, off_t at, size_t n)
{
	if (pread(fd, got, n, at) != (ssize_t)n)
		return 0;
	for (size_t i = 0; i < n; i++)
		if (got[i])
			return 0;
	return 1;
}

int
main(int argc, char **argv)
{
	off_t far[] = { 1200000000LL, 5000000000LL, 60000000000LL };
	char path[256], other[256], name[64];
	struct statfs a, b;
	struct stat st;
	long long wrote = 0;
	int fd, ok, stat, e;

	if (argc != 2)
		return 1;
	snprintf(path, sizeof(path), "%s/tmpfstest.%d", argv[1], getpid());
	snprintf(other, sizeof(other), "%s.b", path);
	if ((fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600)) == -1)
		return perror(path), 1;

	/* 7 MB of data, over the places where the table changes */
	for (int i = 0; i < 7; i++) {
		fill(i);
		if (pwrite(fd, buf, MB, i * MB) != MB)
			break;
	}
	ok = 1;
	for (int i = 0; i < 7; i++) {
		fill(i);
		ok &= pread(fd, got, MB, i * MB) == MB &&
		    memcmp(buf, got, MB) == 0;
	}
	CHECK("7 MB written and read", ok);
	fstat(fd, &st);
	CHECK("... counted", st.st_blocks == 7 * MB / 512);
	ftruncate(fd, 5 * MB + 100);
	ftruncate(fd, 7 * MB);
	fstat(fd, &st);
	fill(5);
	CHECK("cut at 5 MB + 100", pread(fd, got, 100, 5 * MB) == 100 &&
	    memcmp(buf, got, 100) == 0 && zeros(fd, 5 * MB + 100, MB) &&
	    st.st_blocks == (5 * MB + 4096) / 512);
	ftruncate(fd, 3 * MB);
	ftruncate(fd, 100);
	ftruncate(fd, 7 * MB);
	fill(0);
	CHECK("cut at 100", pread(fd, got, 100, 0) == 100 &&
	    memcmp(buf, got, 100) == 0 && zeros(fd, 100, MB) &&
	    zeros(fd, 4 * MB, MB));

	for (size_t i = 0; i < sizeof(far) / sizeof(far[0]); i++) {
		snprintf(name, sizeof(name), "a byte at %lld", (long long)far[i]);
		CHECK(name, pwrite(fd, "x", 1, far[i]) == 1 &&
		    pread(fd, got, 2, far[i]) == 1 && got[0] == 'x' &&
		    zeros(fd, far[i] - MB, MB));
	}
	CHECK("... at 100 GB: EFBIG", pwrite(fd, "x", 1, 100000000000LL) == -1 &&
	    errno == EFBIG);
	ftruncate(fd, 0);

	/* until it is full */
	statfs(argv[1], &a);
	while (write(fd, buf, MB) == MB)
		wrote += MB;
	e = errno;
	printf("wrote %lld MB of %lld that were free\n", wrote / MB,
	    (long long)(a.f_bavail * a.f_bsize / MB));
	errno = e;
	CHECK("full: ENOSPC", e == ENOSPC);
	CHECK("... after what df promised", llabs(wrote -
	    (long long)a.f_bavail * a.f_bsize) < 64 * MB);
	stat = system("/bin/ls / > /dev/null");
	CHECK("... programs still start", stat == 0);
	ftruncate(fd, 0);
	statfs(argv[1], &b);
	CHECK("... and it comes back", llabs((long long)(a.f_bavail -
	    b.f_bavail)) * a.f_bsize < 64 * MB);
	close(fd);
	fd = open(other, O_RDWR | O_CREAT, 0600);
	CHECK("a new file", fd != -1 && write(fd, "x", 1) == 1);
	unlink(other);
	unlink(path);
	printf("tmpfstest: %d passed, %d failed\n", passed, failed);
	return failed != 0;
}
