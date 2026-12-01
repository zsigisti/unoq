/*
 * fcntl(2) POSIX record-lock tests: read/write range conflicts,
 * non-blocking EAGAIN, F_GETLK reporting, blocking F_SETLKW wake,
 * F_UNLCK, close-releases-locks, and lockf(3) on top.
 * usage: fcntltest [dir]
 */
#include <sys/types.h>
#include <sys/file.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>

static int pass, fail;

#define CHECK(cond, what) do { \
	if (cond) { pass++; printf("ok   %s\n", what); } \
	else { fail++; printf("FAIL %s\n", what); } \
} while (0)

static char path[256];

static void
setflock(struct flock *fl, short type, off_t start, off_t len)
{
	memset(fl, 0, sizeof(*fl));
	fl->l_type = type;
	fl->l_whence = SEEK_SET;
	fl->l_start = start;
	fl->l_len = len;
}

int
main(int argc, char **argv)
{
	const char *dir = argc > 1 ? argv[1] : "/tmp";
	int fd, fd2, st;
	pid_t pid;
	struct flock fl;

	setbuf(stdout, NULL);
	snprintf(path, sizeof(path), "%s/fcntltest.%d", dir, (int)getpid());
	unlink(path);
	fd = open(path, O_RDWR | O_CREAT, 0600);
	CHECK(fd >= 0, "open");
	if (ftruncate(fd, 4096) != 0)
		printf("warn: ftruncate: %s\n", strerror(errno));

	/* a write lock on [0,100) */
	setflock(&fl, F_WRLCK, 0, 100);
	CHECK(fcntl(fd, F_SETLK, &fl) == 0, "F_SETLK write [0,100)");

	/* same process, another fd: locks are per-process, no self-conflict */
	fd2 = open(path, O_RDWR);
	CHECK(fd2 >= 0, "second open");
	setflock(&fl, F_WRLCK, 50, 50);
	CHECK(fcntl(fd2, F_SETLK, &fl) == 0,
	    "same-process overlapping write ok");

	/* a child process must not conflict with itself but with parent */
	pid = fork();
	CHECK(pid >= 0, "fork");
	if (pid == 0) {
		/* child: nonblocking write on the held range fails */
		setflock(&fl, F_WRLCK, 0, 100);
		if (fcntl(fd2, F_SETLK, &fl) == 0 || errno != EAGAIN)
			_exit(2);
		/* F_GETLK reports the parent's lock */
		setflock(&fl, F_WRLCK, 0, 100);
		if (fcntl(fd2, F_GETLK, &fl) != 0)
			_exit(3);
		if (fl.l_type != F_WRLCK || fl.l_pid != getppid() ||
		    fl.l_start != 0 || fl.l_len != 100)
			_exit(4);
		/* disjoint range is free */
		setflock(&fl, F_WRLCK, 200, 50);
		if (fcntl(fd2, F_SETLK, &fl) != 0)
			_exit(5);
		/* read lock on held range also fails */
		setflock(&fl, F_RDLCK, 0, 100);
		if (fcntl(fd2, F_SETLK, &fl) == 0 || errno != EAGAIN)
			_exit(6);
		/* read locks on disjoint range coexist */
		setflock(&fl, F_RDLCK, 200, 50);
		if (fcntl(fd2, F_SETLK, &fl) != 0)
			_exit(7);
		setflock(&fl, F_UNLCK, 200, 50);
		fcntl(fd2, F_SETLK, &fl);
		_exit(0);
	}
	st = 0;
	waitpid(pid, &st, 0);
	CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0,
	    "child: EAGAIN, F_GETLK, disjoint ok");

	/* F_GETLK on a free range reports F_UNLCK */
	setflock(&fl, F_WRLCK, 500, 10);
	CHECK(fcntl(fd, F_GETLK, &fl) == 0 && fl.l_type == F_UNLCK,
	    "F_GETLK free range -> F_UNLCK");

	/* blocking F_SETLKW wakes when the holder unlocks */
	pid = fork();
	CHECK(pid >= 0, "fork2");
	if (pid == 0) {
		setflock(&fl, F_WRLCK, 0, 100);
		if (fcntl(fd2, F_SETLKW, &fl) != 0) {
			printf("child F_SETLKW: %s\n", strerror(errno));
			_exit(1);
		}
		_exit(0);
	}
	usleep(300000);
	setflock(&fl, F_UNLCK, 0, 100);
	CHECK(fcntl(fd, F_SETLK, &fl) == 0, "parent F_UNLCK [0,100)");
	st = 0;
	waitpid(pid, &st, 0);
	CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0,
	    "blocking F_SETLKW completed after unlock");

	/* read locks coexist across processes; write conflicts with read */
	setflock(&fl, F_RDLCK, 300, 100);
	CHECK(fcntl(fd, F_SETLK, &fl) == 0, "parent read lock [300,400)");
	pid = fork();
	CHECK(pid >= 0, "fork3");
	if (pid == 0) {
		/* another reader is fine */
		setflock(&fl, F_RDLCK, 300, 100);
		if (fcntl(fd2, F_SETLK, &fl) != 0)
			_exit(1);
		/* a writer is not */
		setflock(&fl, F_WRLCK, 300, 100);
		if (fcntl(fd2, F_SETLK, &fl) == 0 || errno != EAGAIN)
			_exit(2);
		_exit(0);
	}
	st = 0;
	waitpid(pid, &st, 0);
	CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0,
	    "child: shared read ok, write EAGAIN");
	setflock(&fl, F_UNLCK, 300, 100);
	fcntl(fd, F_SETLK, &fl);

	/* close() drops every lock the process holds on the file */
	setflock(&fl, F_WRLCK, 600, 100);
	CHECK(fcntl(fd, F_SETLK, &fl) == 0, "parent write lock [600,700)");
	pid = fork();
	CHECK(pid >= 0, "fork4");
	if (pid == 0) {
		setflock(&fl, F_WRLCK, 600, 100);
		if (fcntl(fd2, F_SETLK, &fl) == 0 || errno != EAGAIN)
			_exit(1);
		_exit(0);
	}
	waitpid(pid, &st, 0);
	CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "child saw held lock");
	close(fd);			/* any close releases, even with fd2 open */
	pid = fork();
	if (pid == 0) {
		setflock(&fl, F_WRLCK, 600, 100);
		if (fcntl(fd2, F_SETLK, &fl) != 0)
			_exit(1);
		_exit(0);
	}
	waitpid(pid, &st, 0);
	CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0,
	    "close released the parent's locks");
	close(fd2);

	/* lockf(3) rides on fcntl */
	fd = open(path, O_RDWR);
	fd2 = open(path, O_RDWR);
	CHECK(fd >= 0 && fd2 >= 0, "reopen");
	CHECK(lockf(fd, F_LOCK, 0) == 0, "lockf F_LOCK whole file");
	pid = fork();
	if (pid == 0) {
		struct flock q;
		setflock(&q, F_WRLCK, 0, 0);	/* to EOF */
		if (fcntl(fd2, F_SETLK, &q) == 0 || errno != EAGAIN)
			_exit(1);
		_exit(0);
	}
	waitpid(pid, &st, 0);
	CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0,
	    "lockf conflicts with fcntl range");
	CHECK(lockf(fd, F_ULOCK, 0) == 0, "lockf F_ULOCK");
	close(fd);
	unlink(path);

	printf("fcntltest: %d passed, %d failed\n", pass, fail);
	return fail != 0;
}
