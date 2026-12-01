/*
 * ABI fill-in tests: break/sbrk, closefrom, mlock family, mquery,
 * pathconf family, waitid.  Each exercises success and error paths.
 * usage: abitest [dir]
 */
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/mman.h>
#include <sys/siginfo.h>
#include <sys/stat.h>
#include <sys/param.h>
#include <signal.h>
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
	long old, nw;
	int fd, fd2;
	pid_t pid;
	siginfo_t si;

	setbuf(stdout, NULL);
	snprintf(path, sizeof(path), "%s/abitest.%d", dir, (int)getpid());

	/* ---- break / sbrk ---- */
	old = (long)sbrk(0);
	CHECK(old != (long)-1, "sbrk(0) returns current break");
	nw = (long)sbrk(8192);
	CHECK(nw == old, "sbrk(8192) returns old break");
	CHECK((long)sbrk(0) == old + 8192, "break grew by 8192");
	nw = (long)sbrk(-4096);
	CHECK(nw == old + 8192, "sbrk(-4096) returns old break");
	if (nw == -1)
		printf("sbrk shrink errno=%d %s\n", errno, strerror(errno));
	CHECK((long)sbrk(0) == old + 4096, "break shrank by 4096");

	/* ---- closefrom ---- */
	fd = open(path, O_RDWR | O_CREAT, 0600);
	CHECK(fd >= 0, "open for closefrom");
	fd2 = dup(fd);
	CHECK(fd2 > fd, "dup for closefrom");
	CHECK(closefrom(fd2 + 1) == 0, "closefrom above top fd");
	CHECK(fcntl(fd2, F_GETFD) != -1, "fd below closefrom survives");
	CHECK(closefrom(fd) == 0, "closefrom closes range");
	CHECK(fcntl(fd, F_GETFD) == -1 && errno == EBADF,
	    "closefrom closed the range");
	CHECK(closefrom(-1) == -1 && errno == EBADF,
	    "closefrom(-1) -> EBADF");

	/* ---- mlock family ---- */
	CHECK(mlockall(MCL_CURRENT | MCL_FUTURE) == 0, "mlockall ok");
	CHECK(mlockall(0x40) == -1 && errno == EINVAL, "mlockall bad flags");
	CHECK(munlockall() == 0, "munlockall ok");
	{
		char *m = malloc(4096);
		CHECK(mlock(m, 4096) == 0, "mlock ok");
		CHECK(munlock(m, 4096) == 0, "munlock ok");
		free(m);
	}

	/* ---- mquery ---- */
	CHECK(mquery(NULL, 4096, PROT_READ | PROT_WRITE,
	    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) == 0,
	    "mquery anon rw");
	CHECK(mquery(NULL, 0, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS,
	    -1, 0) == MAP_FAILED && errno == EINVAL, "mquery len 0 -> EINVAL");
	CHECK(mquery(NULL, 4096, PROT_READ | PROT_WRITE | PROT_EXEC,
	    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) == MAP_FAILED && errno == ENOTSUP,
	    "mquery W^X -> ENOTSUP");
	CHECK(mquery(NULL, 4096, PROT_READ,
	    MAP_PRIVATE, -1, 0) == MAP_FAILED && errno == EBADF,
	    "mquery file map without fd -> EBADF");
	fd = open(path, O_RDONLY);
	CHECK(fd >= 0, "open for mquery");
	CHECK(mquery(NULL, 4096, PROT_READ, MAP_PRIVATE, fd, 0) == 0,
	    "mquery file map ok");
	CHECK(mquery(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED,
	    fd, 0) == MAP_FAILED && errno == EACCES,
	    "mquery shared write on O_RDONLY -> EACCES");
	close(fd);

	/* ---- pathconf ---- */
	CHECK(pathconf("/", _PC_NAME_MAX) == 255, "pathconf NAME_MAX");
	CHECK(pathconf("/", _PC_PATH_MAX) == 1024, "pathconf PATH_MAX");
	CHECK(pathconf("/nonexistent-dir-xyz", _PC_NAME_MAX) == -1 &&
	    errno == ENOENT, "pathconf missing -> ENOENT");
	CHECK(pathconf("/", 9999) == -1 && errno == EINVAL,
	    "pathconf bad name -> EINVAL");
	CHECK(pathconfat(AT_FDCWD, "/", _PC_LINK_MAX, 0) == LINK_MAX,
	    "pathconfat ok");
	fd = open("/", O_RDONLY | O_DIRECTORY);
	if (fd < 0)
		fd = open("/", O_RDONLY);
	CHECK(fd >= 0, "open dir for fpathconf");
	CHECK(fpathconf(fd, _PC_NAME_MAX) == 255, "fpathconf NAME_MAX");
	CHECK(fpathconf(fd, 9999) == -1 && errno == EINVAL,
	    "fpathconf bad name -> EINVAL");
	CHECK(fpathconf(-1, _PC_NAME_MAX) == -1 && errno == EBADF,
	    "fpathconf bad fd -> EBADF");
	close(fd);

	/* ---- waitid ---- */
	memset(&si, 0, sizeof(si));
	CHECK(waitid(P_ALL, 0, &si, WEXITED | WNOHANG) == -1 &&
	    errno == ECHILD, "waitid WNOHANG no children -> ECHILD");
	CHECK(waitid(P_ALL, 0, &si, WEXITED | WNOHANG | 0x4000) == -1 &&
	    errno == EINVAL, "waitid bad option -> EINVAL");
	CHECK(waitid((idtype_t)9, 0, &si, WEXITED) == -1 &&
	    errno == EINVAL, "waitid bad idtype -> EINVAL");
	CHECK(waitid(P_ALL, 0, &si, WNOHANG) == -1 && errno == EINVAL,
	    "waitid no event flags -> EINVAL");

	pid = fork();
	CHECK(pid >= 0, "fork for waitid");
	if (pid == 0) {
		_exit(42);
	}
	CHECK(waitid(P_PID, pid, &si, WEXITED) == 0, "waitid reaps child");
	CHECK(si.si_signo == SIGCHLD && si.si_code == CLD_EXITED &&
	    si.si_pid == pid && si.si_status == 42,
	    "waitid si: exited 42");

	pid = fork();
	CHECK(pid >= 0, "fork2 for waitid");
	if (pid == 0) {
		kill(getpid(), SIGTERM);
		_exit(0);
	}
	CHECK(waitid(P_PID, pid, &si, WEXITED) == 0, "waitid killed child");
	CHECK(si.si_code == CLD_KILLED && si.si_status == SIGTERM,
	    "waitid si: killed by SIGTERM");

	/* WNOHANG with a live child: returns 0, si_pid 0 */
	pid = fork();
	CHECK(pid >= 0, "fork for waitid WNOHANG");
	if (pid == 0) {
		sleep(2);
		_exit(0);
	}
	memset(&si, 0, sizeof(si));
	CHECK(waitid(P_PID, pid, &si, WEXITED | WNOHANG) == 0 &&
	    si.si_pid == 0, "waitid WNOHANG live child -> si_pid 0");
	CHECK(waitid(P_PID, pid, &si, WEXITED) == 0 &&
	    si.si_code == CLD_EXITED, "waitid reaps sleeper");

	pid = fork();
	CHECK(pid >= 0, "fork3 for waitid");
	if (pid == 0) {
		_exit(7);
	}
	CHECK(waitid(P_PID, pid, &si, WEXITED | WNOWAIT) == 0 &&
	    si.si_status == 7, "waitid WNOWAIT peeks status");
	CHECK(waitid(P_PID, pid, &si, WEXITED) == 0 &&
	    si.si_status == 7, "waitid then reaps same zombie");

	CHECK(waitid(P_PID, 999999, &si, WEXITED | WNOHANG) == -1 &&
	    errno == ECHILD, "waitid unknown pid -> ECHILD");

	unlink(path);
	printf("abitest: %d passed, %d failed\n", pass, fail);
	return fail ? 1 : 0;
}
