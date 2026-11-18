/* Small helpers shared by the ipc tests: PASS/FAIL lines and expect(). */
#include <sys/types.h>
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int t_fail;

#define CHECK(name, cond) do {						\
	if (cond)							\
		printf("PASS %s\n", name);				\
	else {								\
		printf("FAIL %s (%s:%d errno %d %s)\n", name, __FILE__, \
		    __LINE__, errno, strerror(errno));			\
		t_fail++;						\
	}								\
	fflush(stdout);							\
} while (0)

static __attribute__((unused)) long
now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000L + ts.tv_nsec / 1000000;
}

/*
 * Read from fd until `want` shows up or ms run out; the text read so
 * far stays in buf (NUL-terminated).  Returns 1 if found.
 */
static __attribute__((unused)) int
expect(int fd, const char *want, int ms, char *buf, size_t bufsz)
{
	size_t len = 0;
	long end = now_ms() + ms;

	buf[0] = 0;
	while (now_ms() < end) {
		struct pollfd pfd = { fd, POLLIN, 0 };
		int left = (int)(end - now_ms());
		if (left < 0)
			left = 0;
		if (poll(&pfd, 1, left) <= 0)
			continue;
		ssize_t n = read(fd, buf + len, bufsz - 1 - len);
		if (n <= 0)
			break;
		len += n;
		buf[len] = 0;
		if (strstr(buf, want))
			return 1;
		if (len > bufsz / 2) {	/* keep the tail */
			memmove(buf, buf + len - bufsz / 4, bufsz / 4);
			len = bufsz / 4;
			buf[len] = 0;
		}
	}
	return strstr(buf, want) != NULL;
}

static __attribute__((unused)) int
t_done(const char *prog)
{
	printf("%s: %s (%d failed)\n", prog, t_fail ? "FAIL" : "ALL PASS",
	    t_fail);
	return t_fail != 0;
}
