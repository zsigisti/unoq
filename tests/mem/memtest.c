/*
 * memtest: uvm/mmap/malloc regression checks.
 *  - MAP_FIXED|__MAP_NOREPLACE must fail EEXIST on an occupied range and
 *    must not clobber the existing mapping (malloc's realloc relies on it).
 *  - mprotect must not drop copy-on-write state of fork-shared pages.
 *  - an absurd mmap() hint must not create a wrapping map entry.
 *  - malloc/realloc churn sanity.
 */
#include <sys/types.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <errno.h>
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
#define ANON (MAP_ANON | MAP_PRIVATE)

int
main(void)
{
	/* ---- MAP_FIXED | __MAP_NOREPLACE ---- */
	void *a = mmap(NULL, 4 * PG, PROT_READ | PROT_WRITE, ANON, -1, 0);
	CHECK("mmap a", a != MAP_FAILED, "%p", a);
	memset(a, 0x5a, 4 * PG);

	/* overlapping fixed+noreplace must fail and leave a alone */
	errno = 0;
	void *b = mmap((char *)a + PG, 2 * PG, PROT_READ | PROT_WRITE,
	    ANON | MAP_FIXED | __MAP_NOREPLACE, -1, 0);
	CHECK("noreplace overlap -> EEXIST",
	    b == MAP_FAILED && errno == EEXIST, "got %p errno %d", b, errno);
	CHECK("a intact after noreplace",
	    ((uint8_t *)a)[PG] == 0x5a && ((uint8_t *)a)[3 * PG] == 0x5a,
	    "clobbered");

	/* non-overlapping fixed+noreplace succeeds (high addr: nothing there) */
	void *want = (void *)0x5000000000UL;
	void *c = mmap(want, 2 * PG, PROT_READ | PROT_WRITE,
	    ANON | MAP_FIXED | __MAP_NOREPLACE, -1, 0);
	CHECK("noreplace free range", c == want, "got %p want %p", c, want);

	/* plain MAP_FIXED still replaces */
	void *d = mmap((char *)a + PG, PG, PROT_READ | PROT_WRITE,
	    ANON | MAP_FIXED, -1, 0);
	CHECK("fixed replace", d == (char *)a + PG, "got %p", d);
	CHECK("replaced page zeroed", ((uint8_t *)d)[0] == 0, "not zero");
	CHECK("a neighbour intact", ((uint8_t *)a)[2 * PG] == 0x5a,
	    "clobbered");
	if (c != MAP_FAILED)
		munmap(c, 2 * PG);

	/* ---- COW across mprotect ---- */
	void *pg = mmap(NULL, PG, PROT_READ | PROT_WRITE, ANON, -1, 0);
	CHECK("mmap cow page", pg != MAP_FAILED, "%p", pg);
	memset(pg, 0xa5, PG);
	pid_t pid = fork();
	if (pid == 0) {
		/* strip write, get it back: COW must survive */
		if (mprotect(pg, PG, PROT_READ) != 0)
			_exit(2);
		if (mprotect(pg, PG, PROT_READ | PROT_WRITE) != 0)
			_exit(3);
		memset(pg, 0x11, PG);
		_exit(0);
	}
	int st = 0;
	waitpid(pid, &st, 0);
	CHECK("child mprotect dance", WIFEXITED(st) && WEXITSTATUS(st) == 0,
	    "status %x", st);
	CHECK("parent page not corrupted by child",
	    ((uint8_t *)pg)[0] == 0xa5 && ((uint8_t *)pg)[PG - 1] == 0xa5,
	    "child write leaked into shared page");
	munmap(pg, PG);

	/* control: plain COW write without mprotect */
	pg = mmap(NULL, PG, PROT_READ | PROT_WRITE, ANON, -1, 0);
	memset(pg, 0x77, PG);
	pid = fork();
	if (pid == 0) {
		memset(pg, 0x22, PG);
		_exit(0);
	}
	waitpid(pid, &st, 0);
	CHECK("plain COW still works",
	    WIFEXITED(st) && ((uint8_t *)pg)[0] == 0x77, "status %x", st);
	munmap(pg, PG);

	/* ---- absurd mmap hint must not wrap the map ---- */
	errno = 0;
	void *h = mmap((void *)0xFFFFFFFFFFFFF000UL, 8 * PG,
	    PROT_READ | PROT_WRITE, ANON, -1, 0);
	CHECK("huge hint rejected", h == MAP_FAILED, "got %p", h);
	/* the process must still be able to fault normally */
	void *ok = mmap(NULL, PG, PROT_READ | PROT_WRITE, ANON, -1, 0);
	CHECK("mmap after huge hint", ok != MAP_FAILED, "%p", ok);
	if (ok != MAP_FAILED) {
		((uint8_t *)ok)[0] = 1;
		CHECK("fault after huge hint", ((uint8_t *)ok)[0] == 1,
		    "fault failed");
		munmap(ok, PG);
	}

	/* ---- malloc/realloc sanity ---- */
	for (int i = 0; i < 200; i++) {
		void *p = malloc(3000 + i * 16);
		void *q = realloc(p, 6000 + i * 16);
		if (q == NULL) {
			CHECK("realloc loop", 0, "i=%d", i);
			break;
		}
		memset(q, i & 0xff, 6000 + i * 16);
		free(q);
	}
	CHECK("realloc loop", 1, "");

	/* page-granular reallocs that grow into a neighbour must not clobber */
	{
		enum { NB = 8, SZ = 64 * 1024 };
		void *bl[NB];
		for (int i = 0; i < NB; i++) {
			bl[i] = malloc(SZ);
			memset(bl[i], i + 1, SZ);
		}
		for (int i = 0; i < NB; i++) {
			void *q = realloc(bl[i], SZ + 32 * 1024);
			if (q == NULL) {
				CHECK("big realloc", 0, "i=%d", i);
				break;
			}
			bl[i] = q;
			memset(q, i + 1, SZ + 32 * 1024);
		}
		int ok = 1;
		for (int i = 0; i < NB; i++)
			for (size_t o = 0; o < SZ; o += 4096)
				if (((uint8_t *)bl[i])[o] != (uint8_t)(i + 1))
					ok = 0;
		CHECK("realloc neighbours intact", ok, "corruption");
		for (int i = 0; i < NB; i++)
			free(bl[i]);
	}

	printf("memtest: %d passed, %d failed\n", npass, nfail);
	return nfail != 0;
}
