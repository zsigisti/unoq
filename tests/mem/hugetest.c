/*
 * hugetest: 2 MiB mappings (kern.1004) behave as the pages they replace,
 * whatever part of one is unmapped, protected, forked, or written by many
 * threads at once, and no memory is lost.  "hugetest speed" times them.
 */
#include <sys/types.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <sys/vmmeter.h>
#include <sys/wait.h>
#include <uvm/uvmexp.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define M2	(2UL << 20)
#define PG	4096UL

static int fails;
static void
ok(int good, const char *what)
{
	printf("%s %s\n", good ? "PASS" : "FAIL", what);
	fflush(stdout);
	fails += !good;
}

static double
now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1e9 + t.tv_nsec;
}

static int
huge(int on)
{
	int mib[2] = { CTL_KERN, 1004 }, old;
	size_t l = sizeof(old);
	sysctl(mib, 2, &old, &l, &on, sizeof(on));
	return old;
}

static long
freepages(void)
{
	int mib[2] = { CTL_VM, VM_UVMEXP };
	struct uvmexp u;
	size_t l = sizeof(u);
	return sysctl(mib, 2, &u, &l, NULL, 0) ? -1 : u.free;
}

static char *
map(size_t n)
{
	char *p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
	return p == MAP_FAILED ? NULL : p;
}

static void
fill(char *p, size_t n, uint64_t seed)
{
	for (size_t i = 0; i < n; i += 8)
		*(uint64_t *)(p + i) = seed + i;
}

static int
same(char *p, size_t n, uint64_t seed)
{
	for (size_t i = 0; i < n; i += 8)
		if (*(uint64_t *)(p + i) != seed + i)
			return 0;
	return 1;
}

static sigjmp_buf jb;
static void segv(int s) { siglongjmp(jb, 1); }
static int
faults(char *p, int write)
{
	if (sigsetjmp(jb, 1))
		return 1;
	if (write)
		*(volatile char *)p = 1;
	else
		(void)*(volatile char *)p;
	return 0;
}

static char *shared;
static volatile int go;
static void *
toucher(void *a)
{
	long id = (long)a;
	while (!go)
		;
	for (size_t i = id * 64; i < 8 * M2; i += PG)
		*(uint64_t *)(shared + i) = i ^ 0x5a5a;
	return NULL;
}

static volatile int stop;
static void *
hammer(void *a)		/* counts in its own word while others split */
{
	volatile uint64_t *w = (uint64_t *)(shared + (long)a * 64 + 5 * PG);
	uint64_t n = 0;
	while (!stop)
		if (*w != n)
			return (void *)1;
		else
			*w = ++n;
	return NULL;
}

static void
tests(void)
{
	pthread_t t[4];
	char *p, *q;
	void *r;
	int st, good;

	p = map(4 * M2);
	good = 1;
	for (size_t i = 0; i < 4 * M2; i += 8)
		if (*(uint64_t *)(p + i) != 0)
			good = 0;
	ok(good, "new memory reads as zeros");
	fill(p, 4 * M2, 1);
	/* holes: start, middle, end, and across two */
	munmap(p + 16 * PG, PG);
	munmap(p + M2 - PG, 2 * PG);
	munmap(p + 4 * M2 - PG, PG);
	ok(same(p, 16 * PG, 1) && same(p + 17 * PG, M2 - 18 * PG, 1 + 17 * PG) &&
	    same(p + M2 + PG, 3 * M2 - 2 * PG, 1 + M2 + PG), "munmap of parts keeps the rest");
	ok(faults(p + 16 * PG, 0) && faults(p + M2, 0) && faults(p + 4 * M2 - PG, 1) &&
	    !faults(p + 17 * PG, 0), "the parts are gone");
	q = mmap(p + 16 * PG, PG, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE | MAP_FIXED, -1, 0);
	ok(q == p + 16 * PG && *(uint64_t *)q == 0, "mapped again: zeros");
	munmap(p, 4 * M2);

	p = map(2 * M2);
	fill(p, 2 * M2, 7);
	mprotect(p + 8 * PG, PG, PROT_READ);
	ok(faults(p + 8 * PG, 1) && !faults(p + 9 * PG, 1) && !faults(p + 7 * PG, 1), "mprotect of one page");
	fill(p + 7 * PG, PG, 7 + 7 * PG); fill(p + 9 * PG, PG, 7 + 9 * PG);
	mprotect(p, 2 * M2, PROT_NONE);
	ok(faults(p, 0) && faults(p + M2 + PG, 0), "mprotect of all, none");
	fflush(stdout);
	if (fork() == 0)
		_exit(!(faults(p, 0) && faults(p + M2 + PG, 1)));
	wait(&st);
	ok(st == 0 && faults(p, 0), "none after a fork too");
	mprotect(p, 2 * M2, PROT_READ | PROT_WRITE);
	ok(same(p, 2 * M2, 7) && !faults(p + 8 * PG, 1), "and back, contents kept");
	fill(p, 2 * M2, 7);
	fflush(stdout);
	if (fork() == 0) {
		int bad = !same(p, 2 * M2, 7);
		fill(p, 2 * M2, 1000);
		bad |= !same(p, 2 * M2, 1000);
		char *z = map(3 * M2);
		fill(z, 3 * M2, 5);
		_exit(bad | !same(z, 3 * M2, 5));
	}
	fill(p + M2, PG, 99);
	wait(&st);
	ok(st == 0 && same(p, M2, 7) && same(p + M2, PG, 99) &&
	    same(p + M2 + PG, M2 - PG, 7 + M2 + PG), "fork: each has its own");
	munmap(p, 2 * M2);

	/* the page tables a small mapping left behind are used again */
	p = map(M2);
	fill(p, 64 * PG, 3);
	munmap(p, M2);
	q = map(M2);
	fill(q, M2, 4);
	ok(same(q, M2, 4), "an address used before");
	munmap(q, M2);

	good = 1;
	for (int k = 0; k < 20; k++) {
		shared = map(8 * M2);
		go = 0;
		for (long i = 0; i < 4; i++)
			pthread_create(&t[i], NULL, toucher, (void *)i);
		go = 1;
		for (int i = 0; i < 4; i++)
			pthread_join(t[i], NULL);
		for (size_t i = 0; i < 8 * M2; i += PG)
			for (size_t j = 0; j < 256; j += 64)
				if (*(uint64_t *)(shared + i + j) != ((i + j) ^ 0x5a5a))
					good = 0;
		munmap(shared, 8 * M2);
	}
	ok(good, "4 threads touch the same memory first");

	good = 1;
	for (int k = 0; k < 30; k++) {
		shared = map(M2);
		stop = 0;
		for (long i = 0; i < 3; i++)
			pthread_create(&t[i], NULL, hammer, (void *)i);
		usleep(500);
		if (k % 3 == 0)
			munmap(shared + 100 * PG, PG);
		else if (k % 3 == 1)
			mprotect(shared + 100 * PG, PG, PROT_READ);
		else if (fork() == 0)
			_exit(0);
		else
			wait(NULL);
		usleep(500);
		stop = 1;
		for (int i = 0; i < 3; i++) {
			pthread_join(t[i], &r);
			good &= r == NULL;
		}
		munmap(shared, M2);
	}
	ok(good, "split while 3 threads write to it");
	/* system calls copy to and from it */
	p = map(2 * M2);
	int fd[2];
	pipe(fd);
	good = 1;
	for (size_t i = 0; i < 2 * M2; i += 5 * PG + 8) {
		uint64_t v = i;
		write(fd[1], &v, 8);
		read(fd[0], p + i, 8);
		good &= *(uint64_t *)(p + i) == i;
	}
	close(fd[0]); close(fd[1]);
	ok(good, "read(2) into it");
	munmap(p, 2 * M2);
}

static void
speed(void)
{
	size_t n = 64 * M2;
	double t = now();
	char *p = map(n);
	for (size_t i = 0; i < n; i += PG)
		p[i] = 1;
	printf("TIME touch %.0f ns a page", (now() - t) / (n / PG));
	uint32_t s = 1;
	uint64_t x = 0;
	t = now();
	for (int i = 0; i < 3000000; i++) {
		s = s * 1664525 + 1013904223;
		x += *(uint32_t *)(p + ((s >> 5) % (n / 4)) * 4);
	}
	printf(", random read %.1f ns", (now() - t) / 3e6);
	t = now();
	munmap(p, n);
	printf(", unmap %.0f us (%d)\n", (now() - t) / 1e3, (int)(x & 1));
}

int
main(int argc, char **argv)
{
	int was;

	signal(SIGSEGV, segv);
	signal(SIGBUS, segv);
	if (argc > 1) {
		was = huge(1); speed(); huge(0); speed(); huge(was);
		return 0;
	}
	was = huge(0);
	tests();
	huge(1);
	tests();
	/* what each round takes comes back */
	long a = freepages();
	for (int i = 0; i < 20; i++) {
		if (fork() == 0) {
			char *p = map(20 * M2);
			fill(p, 20 * M2, i);
			munmap(p + 3 * PG, PG);
			if (fork() == 0) {
				fill(p + M2, M2, 0);
				_exit(0);
			}
			munmap(p + 4 * M2, 4 * M2);
			wait(NULL);
			_exit(0);
		}
		wait(NULL);
	}
	usleep(200000);
	long b = freepages();
	printf("%s 20 rounds of 40 MB: %ld pages fewer free\n", a - b < 300 ? "PASS" : "FAIL", a - b);
	fails += a - b >= 300;
	huge(was);
	printf("hugetest: %d failed\n", fails);
	return fails != 0;
}
