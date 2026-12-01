/*
 * SIGIO tests: F_SETOWN + FIOASYNC (and O_ASYNC via F_SETFL) on a
 * socketpair and on a pipe must deliver SIGIO when data arrives, and
 * on pipe EOF.  Evidence is a signal handler flipping a volatile flag.
 * usage: sigiotest
 */
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <sys/un.h>
#include <sys/ioctl.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <signal.h>

static int pass, fail;
static volatile sig_atomic_t got_sigio;

#define CHECK(cond, what) do { \
	if (cond) { pass++; printf("ok   %s\n", what); } \
	else { fail++; printf("FAIL %s\n", what); } \
} while (0)

static void
on_sigio(int sig)
{
	(void)sig;
	got_sigio = 1;
}

/* wait up to ms for the handler to run */
static int
wait_sigio(int ms)
{
	for (int i = 0; i < ms && !got_sigio; i++)
		usleep(1000);
	return got_sigio;
}

static void
arm(void)
{
	struct sigaction sa;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_sigio;
	sigemptyset(&sa.sa_mask);
	if (sigaction(SIGIO, &sa, NULL) != 0)
		perror("sigaction");
	got_sigio = 0;
}

/* child writes one byte to wfd after a short delay */
static void
spawn_writer(int wfd)
{
	pid_t pid = fork();

	if (pid == 0) {
		usleep(200000);
		if (write(wfd, "x", 1) != 1)
			_exit(1);
		_exit(0);
	}
}

int
main(void)
{
	int sv[2], pfd[2], one = 1;

	setbuf(stdout, NULL);
	arm();

	/* --- socketpair: F_SETOWN + FIOASYNC --- */
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) {
		perror("socketpair");
		return 1;
	}
	CHECK(fcntl(sv[0], F_SETOWN, getpid()) == 0, "sock F_SETOWN");
	CHECK(fcntl(sv[0], F_GETOWN) == (int)getpid(), "sock F_GETOWN");
	CHECK(ioctl(sv[0], FIOASYNC, &one) == 0, "sock FIOASYNC on");

	spawn_writer(sv[1]);
	CHECK(wait_sigio(3000), "SIGIO on socket data arrival");

	/* turning async off stops further signals */
	one = 0;
	CHECK(ioctl(sv[0], FIOASYNC, &one) == 0, "sock FIOASYNC off");
	got_sigio = 0;
	spawn_writer(sv[1]);
	usleep(500000);
	CHECK(!got_sigio, "no SIGIO after FIOASYNC off");
	close(sv[0]);
	close(sv[1]);

	/* O_ASYNC via F_SETFL is the same switch */
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) {
		perror("socketpair2");
		return 1;
	}
	CHECK(fcntl(sv[0], F_SETOWN, getpid()) == 0, "sock2 F_SETOWN");
	int fl = fcntl(sv[0], F_GETFL);
	CHECK(fcntl(sv[0], F_SETFL, fl | O_ASYNC) == 0, "sock2 O_ASYNC set");
	CHECK((fcntl(sv[0], F_GETFL) & O_ASYNC) != 0, "O_ASYNC visible");
	spawn_writer(sv[1]);
	CHECK(wait_sigio(3000), "SIGIO via O_ASYNC on socket");
	close(sv[0]);
	close(sv[1]);

	/* --- pipe: F_SETOWN + FIOASYNC on the read end --- */
	CHECK(pipe(pfd) == 0, "pipe");
	CHECK(fcntl(pfd[0], F_SETOWN, getpid()) == 0, "pipe F_SETOWN");
	CHECK(fcntl(pfd[0], F_GETOWN) == (int)getpid(), "pipe F_GETOWN");
	one = 1;
	CHECK(ioctl(pfd[0], FIOASYNC, &one) == 0, "pipe FIOASYNC on");
	got_sigio = 0;
	spawn_writer(pfd[1]);
	CHECK(wait_sigio(3000), "SIGIO on pipe data arrival");
	close(pfd[0]);
	close(pfd[1]);

	/* EOF on the read end also raises SIGIO */
	CHECK(pipe(pfd) == 0, "pipe2");
	CHECK(fcntl(pfd[0], F_SETOWN, getpid()) == 0, "pipe2 F_SETOWN");
	one = 1;
	CHECK(ioctl(pfd[0], FIOASYNC, &one) == 0, "pipe2 FIOASYNC");
	got_sigio = 0;
	close(pfd[1]);			/* writer gone: EOF */
	CHECK(wait_sigio(3000), "SIGIO on pipe EOF");
	close(pfd[0]);

	printf("sigiotest: %d passed, %d failed\n", pass, fail);
	return fail != 0;
}
