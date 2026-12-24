/*
 * unlinkrace DIR [seconds]: one process creates and removes a file, over and
 * over, while others stat it, so that any of them may drop the last
 * reference to the removed file.  Whoever does has to free it: afterwards
 * the file system must have as many free inodes as before.  Nothing else
 * may create or remove files there meanwhile.
 */
#include <sys/types.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <err.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#define NSTAT	3

static long long
nfree(const char *dir)
{
	struct statfs s;

	if (statfs(dir, &s) != 0)
		err(1, "statfs %s", dir);
	return (long long)s.f_ffree;
}

int
main(int argc, char **argv)
{
	const char *dir = argc > 1 ? argv[1] : ".";
	int secs = argc > 2 ? atoi(argv[2]) : 5;
	long long before, after = 0, rounds = 0;
	pid_t pid[NSTAT];
	char path[256];
	struct stat sb;
	time_t end;

	snprintf(path, sizeof(path), "%s/unlinkrace.%d", dir, (int)getpid());
	before = nfree(dir);
	for (int i = 0; i < NSTAT; i++)
		if ((pid[i] = fork()) == 0)
			for (;;)
				(void)stat(path, &sb);
		else if (pid[i] < 0)
			err(1, "fork");
	for (end = time(NULL) + secs; time(NULL) < end; rounds++) {
		int fd = open(path, O_CREAT | O_EXCL | O_WRONLY, 0600);

		if (fd < 0)
			err(1, "%s", path);
		close(fd);
		if (unlink(path) != 0)
			err(1, "unlink %s", path);
	}
	for (int i = 0; i < NSTAT; i++) {
		kill(pid[i], SIGKILL);
		waitpid(pid[i], NULL, 0);
	}
	/* a last reference may still be on its way through a kernel thread */
	for (int i = 0; i < 20 && (after = nfree(dir)) != before; i++)
		usleep(100000);
	printf("%s unlinkrace %s: %lld rounds, %lld inodes lost\n",
	    after == before ? "PASS" : "FAIL", dir, rounds, before - after);
	return after != before;
}
