/*
 * reaptest: kill a group of CPU hogs at once and reap them, over and
 * over; no round may stall.  wait4 needs the reaper to let go of the dead
 * thread, and the reaper could miss a death that came just as it went to
 * sleep: the parent then waited out the reaper's 1 s timeout.
 *
 *   reaptest [rounds] [children]
 */
#include <sys/wait.h>
#include <err.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#define MAXKIDS	64

static double
now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

int
main(int argc, char **argv)
{
	int rounds = argc > 1 ? atoi(argv[1]) : 500;
	int n = argc > 2 ? atoi(argv[2]) : 8, slow = 0;
	double max = 0, sum = 0;
	pid_t pid[MAXKIDS];

	if (rounds < 1 || n < 1 || n > MAXKIDS)
		errx(2, "usage: reaptest [rounds] [children 1-%d]", MAXKIDS);
	for (int r = 0; r < rounds; r++) {
		for (int i = 0; i < n; i++) {
			if ((pid[i] = fork()) == -1)
				err(1, "fork");
			if (pid[i] == 0)
				for (;;)
					__asm volatile("" ::: "memory");
		}
		usleep(2000);
		double t0 = now_ms();
		for (int i = 0; i < n; i++)
			kill(pid[i], SIGKILL);
		for (int i = 0; i < n; i++)
			if (waitpid(pid[i], NULL, 0) != pid[i])
				err(1, "waitpid");
		double t = now_ms() - t0;
		sum += t;
		if (t > max)
			max = t;
		if (t > 500)
			slow++;
	}
	printf("%s reap: %d rounds of %d: mean %.2f ms, max %.1f ms, "
	    "%d over 500 ms\n", slow ? "FAIL" : "PASS", rounds, n,
	    sum / rounds, max, slow);
	return slow != 0;
}
