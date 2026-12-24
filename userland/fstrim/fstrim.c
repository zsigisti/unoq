/*
 * fstrim: tell the disk which blocks are free, so that a flash card need
 * not keep and move what was deleted long ago.
 *   fstrim [-v] [-m KiB] -a | directory ...
 * -a: every FFS that is mounted for writing.  Free extents shorter than
 * 32 KiB (-m) are left alone.  MIT license, see LICENSE.
 */
#include <sys/param.h>
#include <sys/mount.h>
#include <sys/ioctl.h>
#include <sys/fstrim.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int verbose;
static uint64_t minbytes = 32 * 1024;

static int
trim(const char *dir, int quiet)
{
	struct fs_trim t;
	struct timespec a, b, w0, w1;
	uint64_t bytes = 0, runs = 0;
	double worst = 0, ms;
	int fd = open(dir, O_RDONLY | O_CLOEXEC);

	if (fd < 0) {
		warn("%s", dir);
		return 1;
	}
	sync();			/* so that each group has little left to write */
	clock_gettime(CLOCK_MONOTONIC, &a);
	for (uint32_t g = 0;; g++) {
		memset(&t, 0, sizeof(t));
		t.group = g;
		t.minbytes = minbytes;
		clock_gettime(CLOCK_MONOTONIC, &w0);
		if (ioctl(fd, FIOFSTRIM, &t) < 0) {
			if (errno == ENOENT && g > 0)
				break;
			if (!quiet || errno != EOPNOTSUPP)
				warn("%s", dir);
			close(fd);
			return !(quiet && errno == EOPNOTSUPP);
		}
		clock_gettime(CLOCK_MONOTONIC, &w1);
		ms = (w1.tv_sec - w0.tv_sec) * 1e3 +
		    (w1.tv_nsec - w0.tv_nsec) / 1e6;
		if (ms > worst)
			worst = ms;
		bytes += t.bytes;
		runs += t.runs;
	}
	clock_gettime(CLOCK_MONOTONIC, &b);
	close(fd);
	if (verbose)
		printf("%s: %.1f MiB free in %llu extents, %.2f s, at most "
		    "%.0f ms at a time\n", dir, bytes / 1048576.0,
		    (unsigned long long)runs, (b.tv_sec - a.tv_sec) +
		    (b.tv_nsec - a.tv_nsec) / 1e9, worst);
	return 0;
}

int
main(int argc, char **argv)
{
	struct statfs *m;
	const char *e;
	int c, all = 0, n, rv = 0;

	while ((c = getopt(argc, argv, "am:v")) != -1)
		switch (c) {
		case 'a': all = 1; break;
		case 'v': verbose = 1; break;
		case 'm':
			minbytes = strtonum(optarg, 0, 1 << 20, &e) * 1024;
			if (e != NULL)
				errx(1, "-m %s: %s", optarg, e);
			break;
		default:
			goto usage;
		}
	if (all == (optind < argc)) {
usage:
		fprintf(stderr, "usage: fstrim [-v] [-m KiB] -a | "
		    "directory ...\n");
		return 1;
	}
	for (; optind < argc; optind++)
		rv |= trim(argv[optind], 0);
	if (all) {
		if ((n = getmntinfo(&m, MNT_NOWAIT)) == 0)
			err(1, "getmntinfo");
		for (int i = 0; i < n; i++)
			if (strcmp(m[i].f_fstypename, "ffs") == 0 &&
			    !(m[i].f_flags & MNT_RDONLY))
				rv |= trim(m[i].f_mntonname, 1);
	}
	return rv;
}
