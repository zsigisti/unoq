/*
 * stopkill: SIGKILL has to end a process whatever SIGSTOP and SIGCONT did
 * to it a moment before.  Children that sleep, spin and make system calls
 * get STOP, CONT and KILL with small random gaps, from several processes
 * at once.  A child that is still there 3 s after SIGKILL is a failure.
 * Then two relatives of the same bug: a SIGTERM sent to a sleeping thread of
 * a stopped process has to end it on SIGCONT, and sigwait must not sleep on
 * a signal that has already come.
 *
 * usage: stopkill [seconds [workers]]	(default 5, 4)
 */
#include <sys/types.h>
#include <sys/wait.h>
#include <err.h>
#include <pthread.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

static void
gap(void)
{
	for (volatile int i = arc4random_uniform(3) ? 0 :
	    (int)arc4random_uniform(20000); i > 0; i--)
		;
}

static int
one(int kind)
{
	int st;
	pid_t pid = fork();

	if (pid == -1)
		err(2, "fork");
	if (pid == 0) {
		for (;;) {
			if (kind == 0)
				pause();
			else if (kind == 1)
				getppid();
		}
	}
	gap(); kill(pid, SIGSTOP);
	gap(); kill(pid, SIGCONT);
	if (arc4random_uniform(4) == 0) {	/* killed while stopped */
		gap(); kill(pid, SIGSTOP);
	}
	gap(); kill(pid, SIGKILL);
	for (int ms = 0; ms < 3000; ms++) {
		pid_t r = waitpid(pid, &st, WNOHANG);

		if (r == pid)
			return WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL ? 0 : 2;
		if (ms > 2)
			usleep(1000);
	}
	printf("FAIL kind %d: pid %d survived SIGKILL\n", kind, (int)pid);
	fflush(stdout);
	return 1;
}

/* wait up to 3 s for pid to die of sig */
static int
dies(pid_t pid, int sig)
{
	int st;

	for (int ms = 0; ms < 3000; ms++) {
		if (waitpid(pid, &st, WNOHANG) == pid)
			return WIFSIGNALED(st) && WTERMSIG(st) == sig;
		usleep(1000);
	}
	kill(pid, SIGKILL);
	waitpid(pid, &st, 0);
	return 0;
}

static void *
sleeper(void *arg)
{
	sigset_t t;

	sigemptyset(&t);
	sigaddset(&t, SIGTERM);
	pthread_sigmask(SIG_UNBLOCK, &t, NULL);
	for (;;)
		pause();
	return arg;
}

/* the main thread blocks SIGTERM, so the sleeping one has to take it */
static int
term_while_stopped(void)
{
	pid_t pid = fork();
	int st;

	if (pid == 0) {
		pthread_t t;
		sigset_t s;

		sigemptyset(&s);
		sigaddset(&s, SIGTERM);
		pthread_sigmask(SIG_BLOCK, &s, NULL);
		pthread_create(&t, NULL, sleeper, NULL);
		for (;;)
			pause();
	}
	usleep(30000);
	kill(pid, SIGSTOP);
	waitpid(pid, &st, WUNTRACED);
	usleep(1000);
	kill(pid, SIGTERM);
	usleep(1000);
	kill(pid, SIGCONT);
	return dies(pid, SIGTERM);
}

/* a signal at a time, the next one when the child has answered */
static int
sigwait_rounds(int rounds)
{
	int fd[2], sig, ok = 1;
	pid_t pid;
	sigset_t s;
	char c;

	sigemptyset(&s);
	sigaddset(&s, SIGUSR1);
	sigprocmask(SIG_BLOCK, &s, NULL);
	if (pipe(fd) == -1 || (pid = fork()) == -1)
		err(2, "pipe, fork");
	if (pid == 0) {
		for (;;) {
			sigwait(&s, &sig);
			write(fd[1], "x", 1);
		}
	}
	for (int i = 0; i < rounds && ok; i++) {
		struct pollfd p = { fd[0], POLLIN, 0 };

		gap();
		kill(pid, SIGUSR1);
		if (poll(&p, 1, 3000) != 1) {
			printf("sigwait round %d: no answer\n", i);
			ok = 0;
		} else
			read(fd[0], &c, 1);
	}
	kill(pid, SIGKILL);
	waitpid(pid, &sig, 0);
	return ok;
}

int
main(int argc, char **argv)
{
	int secs = argc > 1 ? atoi(argv[1]) : 5;
	int nw = argc > 2 ? atoi(argv[2]) : 4, bad = 0, st;
	time_t end = time(NULL) + secs;

	for (int w = 0; w < nw; w++) {
		if (fork() == 0) {
			long n = 0;
			int fails = 0;

			while (time(NULL) < end && fails < 3)
				fails += one(n++ % 3) != 0;
			printf("worker %d: %ld children, %d failed\n", w, n, fails);
			fflush(stdout);
			_exit(fails != 0);
		}
	}
	while (wait(&st) > 0)
		bad |= st != 0;
	printf("%s stopkill\n", bad ? "FAIL" : "PASS");
	st = 1;
	for (int i = 0; i < 10; i++)
		st &= term_while_stopped();
	printf("%s SIGTERM to a sleeping thread of a stopped process\n",
	    st ? "PASS" : "FAIL");
	bad |= !st;
	st = sigwait_rounds(50000);
	printf("%s sigwait sees a signal that has already come\n",
	    st ? "PASS" : "FAIL");
	return bad | !st;
}
