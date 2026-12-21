/*
 * nameracetest DIR: processes race to create, link, rename and remove
 * the same few names in DIR.  Lookups run under a shared mount lock and
 * changes under an exclusive one, so every change has to re-check its
 * names (vfs_vops.c, ERELOOKUP).  Afterwards each name must appear at
 * most once in the directory and every survivor must be readable; run
 * fsck on the file system after it for the full check.
 */
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define NPROC	4
#define NNAME	4
#define ROUNDS	4000

static int failed;

/* what a lost race or a file/directory mix-up may legitimately return */
static int
benign(int e)
{
	return e == ENOENT || e == EEXIST || e == ENOTDIR || e == EISDIR ||
	    e == EPERM || e == ENOTEMPTY;
}

static void
fail(const char *what)
{
	printf("FAIL %s\n", what);
	failed++;
}

static void
worker(const char *dir, int id)
{
	char a[256], b[256];
	unsigned r = 2463534242u * (id + 1);

	for (int i = 0; i < ROUNDS; i++) {
		r ^= r << 13; r ^= r >> 17; r ^= r << 5;
		snprintf(a, sizeof(a), "%s/n%u", dir, r % NNAME);
		snprintf(b, sizeof(b), "%s/n%u", dir, (r >> 8) % NNAME);
		switch ((r >> 16) % 6) {
		case 0:
		case 1: {
			int fd = open(a, O_CREAT | O_WRONLY, 0644);
			if (fd >= 0) {
				(void)write(fd, "x", 1);
				close(fd);
			} else if (!benign(errno))
				_exit(10);
			break;
		}
		case 2:
			if (link(a, b) < 0 && !benign(errno))
				_exit(11);
			break;
		case 3:
			if (rename(a, b) < 0 && !benign(errno))
				_exit(12);
			break;
		case 4:
			if (unlink(a) < 0 && !benign(errno))
				_exit(13);
			break;
		case 5:
			if (mkdir(a, 0755) == 0)
				(void)rmdir(a);
			else if (!benign(errno))
				_exit(14);
			break;
		}
	}
	_exit(0);
}

int
main(int argc, char **argv)
{
	const char *dir = argc > 1 ? argv[1] : "/tmp";
	char d[256], p[512];
	int st, seen[NNAME] = { 0 };
	struct dirent *de;
	DIR *dp;

	snprintf(d, sizeof(d), "%s/namerace.%d", dir, (int)getpid());
	if (mkdir(d, 0755) < 0) {
		perror("mkdir");
		return 1;
	}
	for (int i = 0; i < NPROC; i++)
		if (fork() == 0)
			worker(d, i);
	for (int i = 0; i < NPROC; i++) {
		if (wait(&st) < 0)
			fail("wait");
		else if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
			printf("FAIL worker status 0x%x\n", st);
			failed++;
		}
	}
	if ((dp = opendir(d)) == NULL) {
		fail("opendir");
		return 1;
	}
	while ((de = readdir(dp)) != NULL) {
		unsigned n;
		if (de->d_name[0] == '.')
			continue;
		if (sscanf(de->d_name, "n%u", &n) != 1 || n >= NNAME) {
			printf("FAIL stray entry %s\n", de->d_name);
			failed++;
			continue;
		}
		if (seen[n]++) {
			printf("FAIL duplicate entry %s\n", de->d_name);
			failed++;
		}
	}
	closedir(dp);
	for (int n = 0; n < NNAME; n++) {
		struct stat sb;
		if (!seen[n])
			continue;
		snprintf(p, sizeof(p), "%s/n%d", d, n);
		if (lstat(p, &sb) < 0) {
			printf("FAIL lstat %s errno %d\n", p, errno);
			failed++;
			continue;
		}
		if (S_ISDIR(sb.st_mode))
			rmdir(p);
		else
			unlink(p);
	}
	if (rmdir(d) < 0)
		fail("rmdir (not empty?)");
	printf("nameracetest: %s\n", failed ? "FAIL" : "PASS");
	return failed != 0;
}
