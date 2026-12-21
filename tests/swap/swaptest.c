/*
 * swaptest [MB] [swap-path]: needs a small-memory boot.  In QEMU:
 * QEMU_EXTRA="-m 256M" tools/qemu-run.sh with "swaptest 300 /dev/vd0c"
 * (the root there is tmpfs, so the default /swapfile would live in RAM;
 * the UEFI firmware won't start below ~128M).  Makes a swap file,
 * swapctl(SWAP_ON)s it, fills more anonymous memory than RAM holds, then
 * checks every page, forks (COW over swapped pages), checks again, and
 * reads swapctl statistics.  Prints PASS/FAIL lines and a total.
 */
#include <sys/types.h>
#include <sys/mman.h>
#include <sys/swap.h>
#include <sys/wait.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int npass, nfail;
#define CHECK(name, cond, ...) do {					\
	if (cond) { npass++; printf("PASS %s\n", name); }		\
	else { nfail++; printf("FAIL %s: ", name); printf(__VA_ARGS__);	\
	    printf(" (errno %d)\n", errno); }				\
} while (0)

#define PG 4096UL
static uint64_t
pat(size_t pg, size_t w)
{
	return (pg * 0x9e3779b97f4a7c15ULL) ^ (w * 0x2545f4914f6cdd1dULL) ^ 0x5a5a;
}

static size_t
check(uint8_t *m, size_t npg, size_t stride)
{
	size_t bad = 0;
	for (size_t p = 0; p < npg; p += stride) {
		uint64_t *q = (uint64_t *)(m + p * PG);
		if (q[0] != pat(p, 0) || q[511] != pat(p, 511) ||
		    q[200] != pat(p, 200))
			bad++;
	}
	return bad;
}

int
main(int argc, char **argv)
{
	size_t mb = argc > 1 ? atoi(argv[1]) : 160, npg = mb * 256;
	const char *path = argc > 2 ? argv[2] : "/swapfile";
	int isfile = strncmp(path, "/dev/", 5) != 0;
	static char zero[65536];
	int fd, n;
	(void)fd;

	CHECK("swapctl NSWAP before", swapctl(SWAP_NSWAP, NULL, 0) == 0,
	    "got %d", swapctl(SWAP_NSWAP, NULL, 0));
	if (isfile) {
		fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
		CHECK("create swap file", fd >= 0, "open");
		for (size_t i = 0; i < (mb + 32) * 16; i++)
			if (write(fd, zero, sizeof(zero)) != sizeof(zero)) {
				CHECK("fill swap file", 0, "write at %zu", i);
				return 1;
			}
		close(fd);
	}
	CHECK("SWAP_ON", swapctl(SWAP_ON, path, 0) == 0, "swapon");
	if (nfail) {
		/* without swap the fill below just runs the box out of RAM */
		printf("swaptest: %d passed, %d failed (no swap, stopped)\n",
		    npass, nfail);
		return 1;
	}
	CHECK("SWAP_ON twice -> EBUSY",
	    swapctl(SWAP_ON, path, 0) == -1 && errno == EBUSY, "got");

	uint8_t *m = mmap(NULL, npg * PG, PROT_READ | PROT_WRITE,
	    MAP_ANON | MAP_PRIVATE, -1, 0);
	CHECK("mmap", m != MAP_FAILED, "%zu MiB", mb);
	for (size_t p = 0; p < npg; p++) {
		uint64_t *q = (uint64_t *)(m + p * PG);
		for (size_t w = 0; w < 512; w++)
			q[w] = pat(p, w);
	}
	struct swapent se[2];
	n = swapctl(SWAP_STATS, se, 2);
	CHECK("SWAP_STATS", n == 1, "n=%d", n);
	size_t used = n == 1 ? se[0].se_inuse / 8 : 0;
	printf("swap in use: %zu pages of %zu written\n", used, npg);
	CHECK("pages went to swap", used > 1000, "only %zu", used);
	CHECK("all pages intact", check(m, npg, 1) == 0, "bad pages");

	pid_t c = fork();
	if (c == 0) {
		size_t bad = check(m, npg, 3);
		for (size_t p = 0; p < npg; p += 7)	/* COW over swapped */
			*(uint64_t *)(m + p * PG + 8) = ~pat(p, 1);
		for (size_t p = 0; p < npg; p += 7)
			if (*(uint64_t *)(m + p * PG + 8) != ~pat(p, 1))
				bad++;
		_exit(bad ? 1 : 0);
	}
	int st = 0;
	waitpid(c, &st, 0);
	CHECK("child sees + COW-writes swapped pages",
	    WIFEXITED(st) && WEXITSTATUS(st) == 0, "status %x", st);
	CHECK("parent intact after child", check(m, npg, 1) == 0, "bad");
	CHECK("munmap", munmap(m, npg * PG) == 0, "munmap");
	/*
	 * The child's slots go when its address space does, and the
	 * pagedaemon may hold that a moment past waitpid: allow 3 s.
	 * A leak still shows (and makes SWAP_OFF fail).
	 */
	for (int t = 0; t < 30; t++) {
		n = swapctl(SWAP_STATS, se, 2);
		if (n != 1 || se[0].se_inuse < 8 * 4096)
			break;
		usleep(100000);
	}
	CHECK("slots freed after munmap", n == 1 && se[0].se_inuse < 8 * 4096,
	    "inuse %d blocks", n == 1 ? se[0].se_inuse : -1);
	CHECK("SWAP_OFF", swapctl(SWAP_OFF, path, 0) == 0, "swapoff");
	if (isfile)
		unlink(path);
	printf("swaptest: %d passed, %d failed\n", npass, nfail);
	return nfail != 0;
}
