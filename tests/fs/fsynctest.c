/*
 * fsynctest: what fsync() said is on the disk is there after a power cut.
 *
 *   fsynctest write dir     files f<n> of growing and odd sizes, each
 *                           fsync()ed, then <n> in "ack", fsync()ed; for ever
 *   fsynctest check dir     the last KEEP files up to ack hold what they
 *                           should; run after the cut (and fsck)
 */
#include <sys/stat.h>
#include <err.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define KEEP	40
static uint32_t b[80000 / 4], w[80000 / 4];

static size_t
make(uint32_t n)
{
	size_t len = (n * 7919) % (n % 5 ? 9000 : 79000) + 1;

	for (size_t i = 0; i < len / 4 + 1; i++)
		w[i] = (n ^ (uint32_t)i) * 2654435761u;
	return len;
}

int
main(int argc, char **argv)
{
	char path[256];
	uint32_t n = 0;
	int ack, fd, bad = 0;

	if (argc != 3)
		errx(2, "usage: fsynctest write|check dir");
	mkdir(argv[2], 0755);
	snprintf(path, sizeof(path), "%s/ack", argv[2]);
	if ((ack = open(path, O_RDWR | O_CREAT, 0644)) < 0)
		err(1, "%s", path);
	if (pread(ack, &n, sizeof(n), 0) != sizeof(n))
		n = 0;
	if (strcmp(argv[1], "check") == 0) {
		for (uint32_t i = n > KEEP ? n - KEEP + 1 : 1; i <= n; i++) {
			size_t len = make(i);
			ssize_t r = -1;

			snprintf(path, sizeof(path), "%s/f%u", argv[2], i);
			if ((fd = open(path, O_RDONLY)) >= 0) {
				r = read(fd, b, sizeof(b));
				close(fd);
			}
			if (r != (ssize_t)len || memcmp(b, w, len) != 0) {
				printf("LOST %s (%zd of %zu bytes)\n", path, r,
				    len);
				bad++;
			}
		}
		printf("%s fsynctest: %u written, %d lost\n",
		    bad ? "LOST" : "KEPT", n, bad);
		return bad != 0;
	}
	for (n++;; n++) {
		size_t len = make(n), o = 0, k;

		snprintf(path, sizeof(path), "%s/f%u", argv[2], n);
		if ((fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644)) < 0)
			err(1, "%s", path);
		for (; o < len; o += k) {	/* in pieces: it grows */
			k = len - o < 3000 ? len - o : 3000;
			if (write(fd, (char *)w + o, k) != (ssize_t)k)
				err(1, "write");
		}
		if (fsync(fd) != 0)
			err(1, "fsync");
		close(fd);
		if (pwrite(ack, &n, sizeof(n), 0) != sizeof(n) ||
		    fsync(ack) != 0)
			err(1, "ack");
		if (n > KEEP) {
			snprintf(path, sizeof(path), "%s/f%u", argv[2],
			    n - KEEP);
			unlink(path);
		}
	}
}
