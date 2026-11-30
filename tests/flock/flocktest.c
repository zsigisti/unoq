/*
 * flock(2) tests: exclusive/shared/nonblock/unlock/close-release,
 * dup() sharing, and a blocking flock waking on release.
 * usage: flocktest [dir]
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

int
main(int argc, char **argv)
{
	const char *dir = argc > 1 ? argv[1] : "/tmp";
	int fd, fd2, st;
	pid_t pid;

	setbuf(stdout, NULL);
	snprintf(path, sizeof(path), "%s/flocktest.%d", dir, (int)getpid());
	unlink(path);
	fd = open(path, O_RDWR | O_CREAT, 0600);
	CHECK(fd >= 0, "open");

	/* exclusive lock, then a second description must fail NB */
	CHECK(flock(fd, LOCK_EX | LOCK_NB) == 0, "LOCK_EX|NB first");
	fd2 = open(path, O_RDWR);
	CHECK(fd2 >= 0, "second open");
	CHECK(flock(fd2, LOCK_EX | LOCK_NB) == -1 && errno == EWOULDBLOCK,
	    "LOCK_EX|NB conflicts -> EWOULDBLOCK");
	CHECK(flock(fd2, LOCK_SH | LOCK_NB) == -1 && errno == EWOULDBLOCK,
	    "LOCK_SH|NB conflicts with EX -> EWOULDBLOCK");

	/* shared locks coexist */
	CHECK(flock(fd, LOCK_UN) == 0, "LOCK_UN");
	CHECK(flock(fd, LOCK_SH | LOCK_NB) == 0, "LOCK_SH first");
	CHECK(flock(fd2, LOCK_SH | LOCK_NB) == 0, "LOCK_SH second ok");
	CHECK(flock(fd2, LOCK_EX | LOCK_NB) == -1 && errno == EWOULDBLOCK,
	    "LOCK_EX|NB conflicts with SH -> EWOULDBLOCK");
	CHECK(flock(fd2, LOCK_UN) == 0, "LOCK_UN second");
	CHECK(flock(fd, LOCK_UN) == 0, "LOCK_UN first");

	/* dup() shares the description: relock via dup affects the same lock */
	CHECK(flock(fd, LOCK_EX | LOCK_NB) == 0, "LOCK_EX for dup test");
	int dfd = dup(fd);
	CHECK(dfd >= 0, "dup");
	CHECK(flock(dfd, LOCK_UN) == 0, "dup LOCK_UN releases shared lock");
	CHECK(flock(fd2, LOCK_EX | LOCK_NB) == 0,
	    "lock free after dup released it");
	CHECK(flock(fd2, LOCK_UN) == 0, "cleanup fd2");
	close(dfd);

	/* close releases the lock */
	CHECK(flock(fd, LOCK_EX | LOCK_NB) == 0, "LOCK_EX for close test");
	close(fd);
	CHECK(flock(fd2, LOCK_EX | LOCK_NB) == 0, "close released the lock");
	CHECK(flock(fd2, LOCK_UN) == 0, "cleanup");
	close(fd2);

	/* blocking flock waits for the holder to let go */
	fd = open(path, O_RDWR);
	fd2 = open(path, O_RDWR);
	CHECK(flock(fd, LOCK_EX) == 0, "parent LOCK_EX");
	pid = fork();
	CHECK(pid >= 0, "fork");
	if (pid == 0) {
		/* child: blocking EX must wait, then succeed after parent unlocks */
		printf("child: flocking\n");
		if (flock(fd2, LOCK_EX) != 0) {
			printf("child flock: %s\n", strerror(errno));
			_exit(1);
		}
		printf("child: got lock\n");
		if (flock(fd2, LOCK_UN) != 0)
			_exit(1);
		_exit(0);
	}
	usleep(300000);
	CHECK(flock(fd, LOCK_UN) == 0, "parent unlock wakes child");
	st = 0;
	waitpid(pid, &st, 0);
	CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "blocking flock completed");
	close(fd);
	close(fd2);
	unlink(path);

	printf("flocktest: %d passed, %d failed\n", pass, fail);
	return fail != 0;
}
