/*
 * /dev/rdX raw I/O tests: unaligned-length writes must not smear stale
 * buffer bytes into the tail of the last sector (read-modify-write),
 * and reads at the end of the partition must short-read, not EINVAL.
 * usage: rawtest [/dev/rvd0c]
 */
#include <sys/types.h>
#include <sys/disklabel.h>
#include <sys/dkio.h>
#include <sys/ioctl.h>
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

int
main(int argc, char **argv)
{
	const char *dev = argc > 1 ? argv[1] : "/dev/rvd0c";
	int fd = open(dev, O_RDWR);
	unsigned char buf[2048];
	off_t base;
	ssize_t r;

	setbuf(stdout, NULL);
	CHECK(fd >= 0, "open rd0c");
	if (fd < 0)
		return 1;

	/* scratch area well inside the disk, away from fs structures */
	base = 1000000 * 512;

	/* fill two sectors with a known pattern */
	memset(buf, 0xAA, sizeof(buf));
	CHECK(pwrite(fd, buf, sizeof(buf), base) == (ssize_t)sizeof(buf),
	    "write 2 sectors");
	memset(buf, 0, sizeof(buf));
	CHECK(pread(fd, buf, sizeof(buf), base) == (ssize_t)sizeof(buf),
	    "read back 2 sectors");
	CHECK(buf[0] == 0xAA && buf[1023] == 0xAA, "pattern intact");

	/* short write: only the first 100 bytes may change */
	memset(buf, 0x55, 100);
	CHECK(pwrite(fd, buf, 100, base) == 100, "write 100 bytes");
	memset(buf, 0, sizeof(buf));
	CHECK(pread(fd, buf, 512, base) == 512, "read sector after short w");
	CHECK(buf[0] == 0x55 && buf[99] == 0x55, "short write applied");
	CHECK(buf[100] == 0xAA && buf[511] == 0xAA,
	    "tail of sector preserved (no stale smear)");

	/* 600-byte write spans a sector plus a partial one */
	memset(buf, 0x33, 600);
	CHECK(pwrite(fd, buf, 600, base) == 600, "write 600 bytes");
	memset(buf, 0, sizeof(buf));
	CHECK(pread(fd, buf, 1024, base) == 1024, "read 2 sectors");
	CHECK(buf[0] == 0x33 && buf[599] == 0x33, "600-byte write applied");
	CHECK(buf[600] == 0xAA && buf[1023] == 0xAA,
	    "second sector tail preserved");

	/* unaligned offset still rejected */
	CHECK(pwrite(fd, buf, 10, base + 1) == -1 && errno == EINVAL,
	    "unaligned offset -> EINVAL");

	/* read at end of partition: short read, not EINVAL */
	struct disklabel dl;
	if (ioctl(fd, DIOCGDINFO, &dl) == 0) {
		uint64_t nsec = DL_GETPSIZE(&dl.d_partitions[RAW_PART]);
		off_t last = (off_t)(nsec - 1) * 512;
		memset(buf, 0, sizeof(buf));
		r = pread(fd, buf, 1024, last);
		CHECK(r == 512, "read past end short-reads 512");
		r = pread(fd, buf, 10, (off_t)nsec * 512);
		CHECK(r == 0, "read at end returns 0 (EOF)");
	} else {
		CHECK(0, "DIOCGDINFO (skipped)");
	}

	close(fd);
	printf("%d passed, %d failed\n", pass, fail);
	return fail != 0;
}
