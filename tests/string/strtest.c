/*
 * strtest: libc mem and str routines against byte-by-byte references,
 * every size 0..300 at every source/destination alignment 0..15 (plus a
 * few large sizes), guard bytes around the destination; kernel
 * copyin/copyout through pipe read/write at odd alignments; then speed.
 * usage: strtest [-q]   (-q: correctness only)
 */
#include <sys/time.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

static int nfail;
#define FAIL(...) do { if (nfail++ < 20) printf("FAIL " __VA_ARGS__); } while (0)

#define BUF	(1 << 17)
static unsigned char *A, *B, *R;

static void
fill(unsigned char *p, size_t n, unsigned seed)
{
	for (size_t i = 0; i < n; i++) {
		seed = seed * 1103515245 + 12345;
		p[i] = (unsigned char)(seed >> 16) | 1;	/* no NULs */
	}
}

static void
ref_move(unsigned char *d, const unsigned char *s, size_t n)
{
	if (d < s)
		for (size_t i = 0; i < n; i++) d[i] = s[i];
	else
		for (size_t i = n; i-- > 0;) d[i] = s[i];
}

static int
sgn(int x)
{
	return (x > 0) - (x < 0);
}

static void
test_copy(void)
{
	static const size_t big[] = { 511, 512, 513, 4095, 4096, 4097, 65535,
	    65536, 100003 };
	for (size_t n = 0; n < 300 + sizeof(big) / sizeof(big[0]); n++) {
		size_t len = n < 300 ? n : big[n - 300];
		for (int sa = 0; sa < 16; sa++)
			for (int da = 0; da < 16; da++) {
				if (len > 300 && (sa | da) & 14)
					continue;
				fill(A, len + 64, len * 31 + sa);
				memset(B, 0xa5, len + 64);
				memcpy(B + 16 + da, A + sa, len);
				memcpy(R, B, len + 64);
				for (size_t i = 0; i < len + 64; i++) {
					unsigned char want = (i >= 16 + (size_t)da &&
					    i < 16 + da + len) ? A[sa + i - 16 - da] : 0xa5;
					if (B[i] != want) {
						FAIL("memcpy len %zu sa %d da %d at %zu\n",
						    len, sa, da, i);
						break;
					}
				}
				/* memset */
				memset(B, 0xa5, len + 64);
				memset(B + 16 + da, sa ? sa : 0, len);
				for (size_t i = 0; i < len + 64; i++) {
					unsigned char want = (i >= 16 + (size_t)da &&
					    i < 16 + da + len) ? sa : 0xa5;
					if (B[i] != want) {
						FAIL("memset len %zu c %d da %d\n", len, sa, da);
						break;
					}
				}
				/* bzero */
				memset(B, 0xa5, len + 64);
				bzero(B + 16 + da, len);
				for (size_t i = 0; i < len + 64; i++) {
					unsigned char want = (i >= 16 + (size_t)da &&
					    i < 16 + da + len) ? 0 : 0xa5;
					if (B[i] != want) {
						FAIL("bzero len %zu da %d\n", len, da);
						break;
					}
				}
				if (len > 300)
					continue;
				/* overlapping memmove both ways, and bcopy */
				fill(B, len + 64, len + da);
				memcpy(R, B, len + 64);
				ref_move(R + da, R + sa, len);
				memmove(B + da, B + sa, len);
				if (memcmp(B, R, len + 64) != 0)
					FAIL("memmove len %zu src %d dst %d\n", len, sa, da);
				fill(B, len + 64, len + sa);
				memcpy(R, B, len + 64);
				ref_move(R + da, R + sa, len);
				bcopy(B + sa, B + da, len);
				if (memcmp(B, R, len + 64) != 0)
					FAIL("bcopy len %zu src %d dst %d\n", len, sa, da);
			}
	}
}

static void
test_cmp_str(void)
{
	for (size_t len = 0; len < 300; len++)
		for (int sa = 0; sa < 16; sa++)
			for (int da = 0; da < 16; da += 3) {
				unsigned char *p = A + sa, *q = B + da;
				fill(p, len + 1, len);
				memcpy(q, p, len + 1);
				if (memcmp(p, q, len) != 0 || bcmp(p, q, len) != 0)
					FAIL("memcmp equal len %zu\n", len);
				for (size_t k = 0; k < len; k += 1 + len / 17) {
					unsigned char o = q[k];
					q[k] = o ^ 0x80;
					int want = sgn((int)p[k] - (int)q[k]);
					if (sgn(memcmp(p, q, len)) != want)
						FAIL("memcmp len %zu diff at %zu\n", len, k);
					if (bcmp(p, q, len) == 0)
						FAIL("bcmp len %zu diff at %zu\n", len, k);
					q[k] = o;
				}
				/* strings: p is len non-NUL bytes then NUL */
				p[len] = 0;
				q[len] = 0;
				if (strlen((char *)p) != len)
					FAIL("strlen %zu sa %d\n", len, sa);
				if (strcmp((char *)p, (char *)q) != 0 ||
				    strncmp((char *)p, (char *)q, len + 5) != 0)
					FAIL("strcmp equal %zu\n", len);
				if (len) {
					q[len - 1] ^= 0x40;
					int want = sgn((int)p[len - 1] - (int)q[len - 1]);
					if (sgn(strcmp((char *)p, (char *)q)) != want)
						FAIL("strcmp diff %zu\n", len);
					if (strncmp((char *)p, (char *)q, len - 1) != 0)
						FAIL("strncmp prefix %zu\n", len);
					q[len - 1] ^= 0x40;
					unsigned char c = p[len / 2];
					char *f = strchr((char *)p, c), *r =
					    strrchr((char *)p, c);
					char *mf = memchr(p, c, len);
					size_t i1 = 0, i2 = 0;
					while (p[i1] != c) i1++;
					for (size_t i = 0; i < len; i++)
						if (p[i] == c) i2 = i;
					if (f != (char *)p + i1 || mf != (void *)f)
						FAIL("strchr/memchr %zu\n", len);
					if (r != (char *)p + i2)
						FAIL("strrchr %zu\n", len);
				}
				if (strchr((char *)p, 0) != (char *)p + len)
					FAIL("strchr NUL %zu\n", len);
				if (memchr(p, 0, len) != NULL)
					FAIL("memchr absent %zu\n", len);
			}
}

/* copyin/copyout: write from and read into odd offsets through a pipe */
static void
test_kcopy(void)
{
	int fd[2];
	if (pipe(fd) < 0) {
		FAIL("pipe\n");
		return;
	}
	for (size_t len = 1; len < 8192; len = len * 3 / 2 + 1)
		for (int sa = 0; sa < 16; sa += 5)
			for (int da = 0; da < 16; da += 7) {
				fill(A + sa, len, len ^ sa);
				memset(B, 0xa5, len + 32);
				if (write(fd[1], A + sa, len) != (ssize_t)len) {
					FAIL("write %zu\n", len);
					return;
				}
				size_t got = 0;
				while (got < len) {
					ssize_t r = read(fd[0], B + 16 + da + got, len - got);
					if (r <= 0) {
						FAIL("read %zu\n", len);
						return;
					}
					got += r;
				}
				if (memcmp(B + 16 + da, A + sa, len) != 0 ||
				    B[15 + da] != 0xa5 || B[16 + da + len] != 0xa5)
					FAIL("pipe copy len %zu sa %d da %d\n", len, sa, da);
			}
	close(fd[0]);
	close(fd[1]);
}

static double
now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

static void
speed(void)
{
	static const size_t sz[] = { 16, 64, 256, 4096, 65536 };
	for (size_t k = 0; k < 5; k++) {
		size_t n = sz[k], iters = (256u << 20) / n;
		double t = now();
		for (size_t i = 0; i < iters; i++) {
			memcpy(B + (i & 7), A + (i & 15), n);
			__asm__ volatile("" ::: "memory");
		}
		double dc = now() - t;
		t = now();
		for (size_t i = 0; i < iters; i++) {
			memset(B + (i & 7), (int)i, n);
			__asm__ volatile("" ::: "memory");
		}
		double ds = now() - t;
		printf("speed %6zu B: memcpy %7.0f MB/s  memset %7.0f MB/s\n", n,
		    256.0 * 1.048576 / dc, 256.0 * 1.048576 / ds);
	}
	int fd[2];
	pipe(fd);
	double t = now();
	size_t total = 0;
	while (total < (128u << 20)) {
		write(fd[1], A, 16384);
		ssize_t r = read(fd[0], B, 16384);
		total += r > 0 ? r : 0;
	}
	printf("speed pipe 16 KiB write+read: %.0f MB/s\n",
	    total / 1e6 / (now() - t));
}

int
main(int argc, char **argv)
{
	A = malloc(BUF);
	B = malloc(BUF);
	R = malloc(BUF);
	test_copy();
	test_cmp_str();
	test_kcopy();
	printf("strtest: %s (%d failures)\n", nfail ? "FAIL" : "PASS", nfail);
	if (!(argc > 1 && strcmp(argv[1], "-q") == 0))
		speed();
	return nfail != 0;
}
