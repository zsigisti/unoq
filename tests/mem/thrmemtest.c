/*
 * thrmemtest [seconds] [threads] [mode]: threads allocate, fill, check and
 * free memory of all sizes at once, through malloc (m), mmap (p), or malloc
 * with private file mappings beside it (f, needs a writable /tmp); all three
 * by default.  Every word written names its thread, round and place, so a wrong
 * one tells whose data it is.  Blocks change hands, so many are freed by
 * another thread than the one that allocated them.  Half the rounds only zero the block, as code
 * that builds hash tables does.
 */
#include <sys/mman.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define KEEP	6
#define SWAPS	8
struct blk {
	uint64_t *p, t, r;
	size_t n;
};
static struct blk swaps[SWAPS];
static pthread_mutex_t swapm = PTHREAD_MUTEX_INITIALIZER;
static volatile int stop;
static int use_mmap;
static long bad, rounds;

static uint64_t
tag(uint64_t t, uint64_t r, size_t i)
{
	return 0xA5ull << 56 | t << 48 | (r & 0xffffff) << 24 | (i & 0xffffff);
}

static void
report(const char *what, uint64_t t, uint64_t r, uint64_t *p, size_t n,
    size_t i, uint64_t want)
{
	uint64_t got = p[i];

	if (__atomic_add_fetch(&bad, 1, __ATOMIC_RELAXED) > 8)
		return;
	printf("BAD %s thread %d round %llu: %p + %zu of %zu words: %016llx, "
	    "want %016llx; again %016llx\n", what, (int)t, (long long)r,
	    (void *)p, i, n, (long long)got, (long long)want,
	    (long long)((volatile uint64_t *)p)[i]);
	fflush(stdout);
}

/* map a file, look at all of it, unmap it: what git does per loose object */
#define NFILES	12
static int use_files;

static size_t
fwords(int f)
{
	return 300 + f * 911;		/* 2 KiB to 80 KiB, no whole pages */
}

static void
makefiles(int del)
{
	char path[64];

	for (int f = 0; f < NFILES; f++) {
		size_t n = fwords(f);
		uint64_t *b = malloc(n * 8);
		int fd;

		snprintf(path, sizeof(path), "/tmp/thrmem.%d", f);
		unlink(path);
		if (!del) {
			for (size_t i = 0; i < n; i++)
				b[i] = tag(0xF0 + f, 0, i);
			fd = open(path, O_RDWR | O_CREAT, 0600);
			if (fd < 0 || write(fd, b, n * 8) != (ssize_t)n * 8) {
				perror(path);
				exit(1);
			}
			close(fd);
		}
		free(b);
	}
}

static void
filemap(int f)
{
	char path[64];
	size_t n = fwords(f);
	uint64_t *m;
	int fd;

	snprintf(path, sizeof(path), "/tmp/thrmem.%d", f);
	if ((fd = open(path, O_RDONLY)) < 0)
		return;
	m = mmap(NULL, n * 8, PROT_READ, MAP_PRIVATE, fd, 0);
	close(fd);
	if (m == MAP_FAILED)
		return;
	for (size_t i = 0; i < n; i++)
		if (m[i] != tag(0xF0 + f, 0, i)) {
			report("file", 0xF0 + f, 0, m, n, i, tag(0xF0 + f, 0, i));
			break;
		}
	munmap(m, n * 8);
}

static void *
run(void *arg)
{
	uint64_t t = (uintptr_t)arg, seed = t * 7919 + 1;
	uint64_t *p[KEEP] = { 0 }, rnd[KEEP] = { 0 }, own[KEEP] = { 0 }, r = 0;
	size_t n[KEEP] = { 0 };

	while (!stop) {
		int k;

		r++;
		seed = seed * 6364136223846793005ull + 1442695040888963407ull;
		k = (seed >> 33) % KEEP;
		if (use_files)
			filemap((seed >> 20) % NFILES);
		if ((seed >> 60) < 6) {		/* trade with another thread */
			struct blk *b = &swaps[(seed >> 55) % SWAPS], o;

			pthread_mutex_lock(&swapm);
			o = *b;
			*b = (struct blk){ p[k], own[k], rnd[k], n[k] };
			pthread_mutex_unlock(&swapm);
			p[k] = o.p; own[k] = o.t; rnd[k] = o.r; n[k] = o.n;
		}
		if (p[k] != NULL) {
			for (size_t i = 0; i < n[k]; i++) {
				uint64_t w = rnd[k] & 1 ? tag(own[k], rnd[k], i) : 0;
				if (p[k][i] != w) {
					report("kept", own[k], rnd[k], p[k], n[k], i, w);
					break;
				}
			}
			if (!use_mmap && ((seed >> 25) & 3) == 0) {
				/* resize it: what stays must be the same */
				size_t nn = 64 + (seed >> 36) % (n[k] * 2);
				uint64_t *q = realloc(p[k], nn * 8);

				if (q != NULL) {
					p[k] = q;
					if (nn < n[k])
						n[k] = nn;
					for (size_t i = 0; i < n[k]; i++) {
						uint64_t w = rnd[k] & 1 ?
						    tag(own[k], rnd[k], i) : 0;
						if (q[i] != w) {
							report("resized", own[k],
							    rnd[k], q, n[k], i, w);
							break;
						}
					}
					if (nn > n[k])	/* the new part is ours too */
						memset(q + n[k], 0xEE, (nn - n[k]) * 8);
				}
			}
			if (use_mmap)
				munmap(p[k], n[k] * 8);
			else if ((seed >> 27) & 1 || ((seed >> 25) & 3) != 0)
				free(p[k]);
			else
				continue;	/* keep it, check it again later */
		}
		/* 512 bytes to 1 MiB, every power of two as often */
		n[k] = ((size_t)64 << ((seed >> 40) % 11)) + (seed >> 50) % 512;
		rnd[k] = r;
		own[k] = t;
		if (use_mmap) {
			p[k] = mmap(NULL, n[k] * 8, PROT_READ | PROT_WRITE,
			    MAP_ANON | MAP_PRIVATE, -1, 0);
			if (p[k] == MAP_FAILED)
				p[k] = NULL;
		} else
			p[k] = malloc(n[k] * 8);
		if (p[k] == NULL) {
			n[k] = 0;
			continue;
		}
		if (r & 1)
			for (size_t i = 0; i < n[k]; i++)
				p[k][i] = tag(t, r, i);
		else {
			memset(p[k], 0, n[k] * 8);
			for (size_t i = 0; i < n[k]; i++)
				if (p[k][i] != 0) {
					report("zeroed", t, r, p[k], n[k], i, 0);
					break;
				}
		}
		__atomic_add_fetch(&rounds, 1, __ATOMIC_RELAXED);
	}
	for (int k = 0; k < KEEP; k++)
		if (p[k] != NULL) {
			if (use_mmap)
				munmap(p[k], n[k] * 8);
			else
				free(p[k]);
		}
	return NULL;
}

int
main(int argc, char **argv)
{
	int secs = argc > 1 ? atoi(argv[1]) : 20;
	int nthr = argc > 2 ? atoi(argv[2]) : 4, failed = 0;
	const char *modes = argc > 3 ? argv[3] : "mpf";

	for (; *modes; modes++) {
		pthread_t th[16];
		struct timespec ts = { secs, 0 };

		use_mmap = *modes == 'p';
		if ((use_files = *modes == 'f'))
			makefiles(0);
		stop = 0;
		bad = rounds = 0;
		memset(swaps, 0, sizeof(swaps));	/* the other allocator's */
		for (int i = 0; i < nthr && i < 16; i++)
			pthread_create(&th[i], NULL, run, (void *)(uintptr_t)(i + 1));
		nanosleep(&ts, NULL);
		stop = 1;
		for (int i = 0; i < nthr && i < 16; i++)
			pthread_join(th[i], NULL);
		printf("%s threads %s: %ld rounds, %ld bad\n",
		    bad ? "FAIL" : "PASS", use_mmap ? "mmap" :
		    use_files ? "malloc + files" : "malloc",
		    rounds, bad);
		failed += bad != 0;
		if (use_files)
			makefiles(1);
	}
	printf("thrmemtest: %d failed\n", failed);
	return failed != 0;
}
