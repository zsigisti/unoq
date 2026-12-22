/* rt name reps cmd...: wall time of each run in ms; output to /dev/null */
#include <sys/wait.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>
int
main(int c, char **v)
{
	int reps = atoi(v[2]);

	printf("RT %-22s", v[1]);
	for (int i = 0; i < reps; i++) {
		struct timespec a, b;
		int st;
		fflush(stdout);
		clock_gettime(CLOCK_MONOTONIC, &a);
		pid_t p = fork();
		if (p == 0) {
			int fd = open("/dev/null", O_WRONLY);
			dup2(fd, 1);
			dup2(fd, 2);
			execvp(v[3], v + 3);
			_exit(127);
		}
		waitpid(p, &st, 0);
		clock_gettime(CLOCK_MONOTONIC, &b);
		printf(" %.1f", (b.tv_sec - a.tv_sec) * 1e3 + (b.tv_nsec - a.tv_nsec) / 1e6);
		if (st != 0)
			printf("(FAILED:%d)", WIFEXITED(st) ? WEXITSTATUS(st) : -WTERMSIG(st));
	}
	printf("\n");
	return 0;
}
