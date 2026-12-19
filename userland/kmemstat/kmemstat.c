/*
 * kmemstat: print the kernel's memory accounting report (kern.memstat,
 * see sys/kern/kern_memstat.c and docs/leak-audit.md).
 *
 *   kmemstat        pages, malloc totals, buckets, buffer cache, pools
 *   kmemstat -s     ... plus every malloc call site with live objects
 *   kmemstat -a     ... plus call sites whose objects are all freed
 *   kmemstat -d     write and drop the buffer cache first (root)
 *
 * Site addresses are kernel text; on the build host
 * tools/kmemsym.sh <saved output> names them from kernel.elf.
 */
#include <sys/types.h>
#include <sys/sysctl.h>
#include <err.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#define KERN_UNOQ_MEMSTAT	200	/* sys/sys/memstat.h */
#define MEMSTAT_SITES		0x1
#define MEMSTAT_ALLSITES	0x2
#define MEMSTAT_DRAIN		0x4

int
main(int argc, char *argv[])
{
	int mib[3] = { CTL_KERN, KERN_UNOQ_MEMSTAT, 0 };
	size_t len = 0;
	char *buf = NULL;
	int ch;

	while ((ch = getopt(argc, argv, "ads")) != -1) {
		switch (ch) {
		case 'a':
			mib[2] |= MEMSTAT_SITES | MEMSTAT_ALLSITES;
			break;
		case 'd':
			mib[2] |= MEMSTAT_DRAIN;
			break;
		case 's':
			mib[2] |= MEMSTAT_SITES;
			break;
		default:
			fprintf(stderr, "usage: kmemstat [-ads]\n");
			return 1;
		}
	}
	for (int tries = 0; tries < 8; tries++) {
		if (sysctl(mib, 3, NULL, &len, NULL, 0) == -1)
			err(1, "sysctl kern.memstat");
		len += len / 4 + 1024;	/* it can grow between the calls */
		if ((buf = realloc(buf, len)) == NULL)
			err(1, NULL);
		if (sysctl(mib, 3, buf, &len, NULL, 0) == 0) {
			fwrite(buf, 1, len > 0 ? len - 1 : 0, stdout);
			return 0;
		}
		if (errno != ENOMEM)
			err(1, "sysctl kern.memstat");
	}
	errx(1, "kern.memstat keeps growing");
}
