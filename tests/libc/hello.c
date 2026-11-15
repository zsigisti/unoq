#include <sys/types.h>
#include <sys/wait.h>
#include <sys/utsname.h>
#include <err.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

int
main(int argc, char *argv[])
{
	struct utsname u;
	char *s, cwd[256];
	pid_t pid;
	int st;

	printf("hello from OpenBSD libc on %s, argc=%d argv[0]=%s\n",
	    uname(&u) == 0 ? u.sysname : "?", argc, argv[0]);
	printf("uname: %s %s %s %s\n", u.sysname, u.release, u.version,
	    u.machine);
	s = malloc(100000);
	snprintf(s, 100000, "%s %d %.3f %#x", "printf works:", 42, 3.14159,
	    255);
	puts(s);
	free(s);
	printf("getcwd: %s\n", getcwd(cwd, sizeof(cwd)));
	printf("pagesize: %d, pid %d, ppid %d\n", getpagesize(), getpid(),
	    getppid());
	time_t t = time(NULL);
	printf("time: %lld\n", (long long)t);
	if ((pid = fork()) == 0) {
		execl("/bin/echo-test", "echo-test", "exec", "from", "fork", NULL);
		err(1, "execl");
	}
	waitpid(pid, &st, 0);
	printf("child exited %d\n", WEXITSTATUS(st));
	return 0;
}
