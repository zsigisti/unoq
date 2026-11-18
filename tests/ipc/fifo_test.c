/*
 * Named pipe tests on the directory given as argv[1] (default /tmp):
 * mkfifo/mkfifoat, blocking and O_NONBLOCK open, EOF, poll, bulk data.
 */
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <signal.h>
#include "tutil.h"

static char path[256];

static void
test_create(const char *dir)
{
	struct stat sb;
	char name[256];
	int dfd;

	snprintf(path, sizeof(path), "%s/fifo.%d", dir, (int)getpid());
	unlink(path);
	CHECK("mkfifo", mkfifo(path, 0644) == 0);
	CHECK("stat says FIFO", stat(path, &sb) == 0 && S_ISFIFO(sb.st_mode) &&
	    (sb.st_mode & 0777) == (0644 & ~umask(022)));
	CHECK("mkfifo on existing -> EEXIST", mkfifo(path, 0644) == -1 &&
	    errno == EEXIST);
	dfd = open(dir, O_RDONLY | O_DIRECTORY);
	snprintf(name, sizeof(name), "fifo2.%d", (int)getpid());
	unlinkat(dfd, name, 0);
	CHECK("mkfifoat", mkfifoat(dfd, name, 0600) == 0 &&
	    fstatat(dfd, name, &sb, 0) == 0 && S_ISFIFO(sb.st_mode));
	unlinkat(dfd, name, 0);
	close(dfd);
}

static void
test_open_semantics(void)
{
	int fd, st;
	pid_t pid;
	char b[16];
	long t0;

	fd = open(path, O_WRONLY | O_NONBLOCK);
	CHECK("O_WRONLY|O_NONBLOCK without reader -> ENXIO", fd == -1 &&
	    errno == ENXIO);
	fd = open(path, O_RDONLY | O_NONBLOCK);
	CHECK("O_RDONLY|O_NONBLOCK without writer opens", fd >= 0);
	CHECK("  ... and reads EOF", read(fd, b, sizeof(b)) == 0);
	close(fd);

	/* blocking reader waits for the writer */
	if ((pid = fork()) == 0) {
		usleep(700000);
		int w = open(path, O_WRONLY);
		write(w, "abc", 3);
		usleep(200000);
		close(w);
		_exit(0);
	}
	t0 = now_ms();
	fd = open(path, O_RDONLY);
	CHECK("blocking O_RDONLY waits for a writer", fd >= 0 &&
	    now_ms() - t0 >= 500);
	ssize_t n = read(fd, b, sizeof(b));
	CHECK("reader gets the data", n == 3 && memcmp(b, "abc", 3) == 0);
	CHECK("EOF once the writer closes", read(fd, b, sizeof(b)) == 0);
	close(fd);
	waitpid(pid, &st, 0);

	/* blocking writer waits for the reader */
	if ((pid = fork()) == 0) {
		usleep(700000);
		int r = open(path, O_RDONLY);
		char c[8];
		_exit(read(r, c, sizeof(c)) == 2 ? 0 : 1);
	}
	t0 = now_ms();
	fd = open(path, O_WRONLY);
	CHECK("blocking O_WRONLY waits for a reader", fd >= 0 &&
	    now_ms() - t0 >= 500);
	write(fd, "hi", 2);
	waitpid(pid, &st, 0);
	CHECK("reader child got it", WIFEXITED(st) && WEXITSTATUS(st) == 0);
	/* reader is gone: EPIPE */
	signal(SIGPIPE, SIG_IGN);
	CHECK("write without reader -> EPIPE", write(fd, "x", 1) == -1 &&
	    errno == EPIPE);
	close(fd);

	fd = open(path, O_RDWR);
	CHECK("O_RDWR opens alone", fd >= 0);
	CHECK("  ... and loops back", write(fd, "q", 1) == 1 &&
	    read(fd, b, 1) == 1 && b[0] == 'q');
	close(fd);
}

static void
test_poll_nonblock(void)
{
	int r, w;
	char b[8];

	r = open(path, O_RDONLY | O_NONBLOCK);
	w = open(path, O_WRONLY | O_NONBLOCK);
	CHECK("nonblocking pair opens", r >= 0 && w >= 0);
	CHECK("empty read -> EAGAIN while a writer exists",
	    read(r, b, sizeof(b)) == -1 && errno == EAGAIN);
	struct pollfd pfd = { r, POLLIN, 0 };
	CHECK("poll: not readable yet", poll(&pfd, 1, 0) == 0);
	write(w, "z", 1);
	CHECK("poll: readable after write", poll(&pfd, 1, 1000) == 1 &&
	    (pfd.revents & POLLIN));
	int fill = 0;
	char big[4096];
	memset(big, 'f', sizeof(big));
	while (write(w, big, sizeof(big)) > 0 && fill < 100)
		fill++;
	CHECK("nonblocking writer fills up -> EAGAIN", errno == EAGAIN &&
	    fill < 100);
	struct pollfd wp = { w, POLLOUT, 0 };
	CHECK("poll: full fifo not writable", poll(&wp, 1, 0) == 0);
	close(w);
	close(r);
}

static void
test_bulk(void)
{
	size_t want = 1 << 20, total = 0;
	unsigned sum = 0, wsum = 0;
	char b[3000];
	int st, fd;
	pid_t pid;

	for (size_t i = 0; i < want; i++)
		wsum = wsum * 33 + (unsigned char)(i * 7);
	if ((pid = fork()) == 0) {
		int w = open(path, O_WRONLY);
		char ob[1777];
		for (size_t i = 0; i < want; ) {
			size_t k;
			for (k = 0; k < sizeof(ob) && i < want; k++, i++)
				ob[k] = (char)(i * 7);
			if (write(w, ob, k) != (ssize_t)k)
				_exit(1);
		}
		_exit(0);
	}
	fd = open(path, O_RDONLY);
	ssize_t n;
	while ((n = read(fd, b, sizeof(b))) > 0) {
		for (ssize_t i = 0; i < n; i++)
			sum = sum * 33 + (unsigned char)b[i];
		total += n;
	}
	close(fd);
	waitpid(pid, &st, 0);
	CHECK("1 MiB writer -> reader, then EOF", total == want &&
	    sum == wsum && WIFEXITED(st) && WEXITSTATUS(st) == 0);
}

/* several writers, PIPE_BUF-sized records must not interleave */
static void
test_atomic(void)
{
	int fd, st, bad = 0, recs = 0;
	char rec[512];
	pid_t pids[4];

	fd = open(path, O_RDWR);	/* keeps it open between writers */
	for (int k = 0; k < 4; k++)
		if ((pids[k] = fork()) == 0) {
			int w = open(path, O_WRONLY);
			memset(rec, 'A' + k, sizeof(rec));
			for (int i = 0; i < 50; i++)
				write(w, rec, sizeof(rec));
			_exit(0);
		}
	while (recs < 200) {
		size_t got = 0;
		while (got < sizeof(rec)) {
			ssize_t n = read(fd, rec + got, sizeof(rec) - got);
			if (n <= 0)
				break;
			got += n;
		}
		for (size_t i = 1; i < sizeof(rec); i++)
			if (rec[i] != rec[0])
				bad++;
		recs++;
	}
	for (int k = 0; k < 4; k++)
		waitpid(pids[k], &st, 0);
	close(fd);
	CHECK("4 writers x 50 records of 512 bytes, none torn", bad == 0 &&
	    recs == 200);
}

int
main(int argc, char *argv[])
{
	const char *dir = argc > 1 ? argv[1] : "/tmp";

	setvbuf(stdout, NULL, _IONBF, 0);
	printf("fifo_test on %s\n", dir);
	test_create(dir);
	test_open_semantics();
	test_poll_nonblock();
	test_bulk();
	test_atomic();
	CHECK("unlink fifo", unlink(path) == 0);
	return t_done("fifo_test");
}
