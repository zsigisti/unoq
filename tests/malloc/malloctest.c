/*
 * malloctest: malloc(3) with and without its fast path (MALLOC_OPTIONS q).
 * Contents survive every kind of allocation, in many threads that free each
 * other's chunks and across fork; double and bogus frees abort; a freed
 * chunk does not come straight back.  "malloctest speed" only times it.
 */
#include <sys/types.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int fails;

static void
ok(int good, const char *what)
{
	printf("%s %s\n", good ? "PASS" : "FAIL", what);
	fails += !good;
}

static double
now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1e9 + t.tv_nsec;
}

struct obj { unsigned char *p; size_t n; unsigned char v; };

static size_t
rsize(uint32_t *s)
{
	*s = *s * 1664525 + 1013904223;
	uint32_t r = *s >> 8;
	switch (r % 16) {
	case 0: return 2048 + (r >> 4) % 20000;
	case 1: case 2: return 512 + (r >> 4) % 1700;
	case 3: return (r >> 4) % 18;
	default: return 1 + (r >> 4) % 300;
	}
}

static int
check(struct obj *o)
{
	for (size_t i = 0; i < o->n; i++)
		if (o->p[i] != o->v)
			return 1;
	return 0;
}

/* swap objects with the other threads through these */
#define NSHARE 512
static struct obj share[NSHARE];
static pthread_mutex_t mtx = PTHREAD_MUTEX_INITIALIZER;
static volatile int bad;

static void *
churn(void *a)
{
	enum { N = 400 };
	struct obj *o = calloc(N, sizeof(*o)), t;
	uint32_t s = (uintptr_t)a * 7919 + 17;
	int rounds = 60000;

	for (int k = 0; k < rounds && !bad; k++) {
		struct obj *q = &o[(s >> 9) % N];
		size_t n = rsize(&s);
		if (q->p && check(q))
			bad = 1;
		switch (s >> 29) {
		case 0:			/* realloc keeps the start */
			if (q->p && n) {
				size_t m = n < q->n ? n : q->n;
				q->p = realloc(q->p, n);
				q->n = m;
				if (check(q))
					bad = 2;
				q->n = n;
				memset(q->p, q->v, n);
				break;
			}
			/* FALLTHROUGH */
		case 1:			/* calloc is zero */
			free(q->p);
			q->p = calloc(1, n); q->n = n; q->v = 0;
			if (check(q))
				bad = 3;
			break;
		case 2:
			freezero(q->p, q->n);
			q->p = NULL; q->n = 0;
			break;
		case 3:
			pthread_mutex_lock(&mtx);
			t = share[s % NSHARE]; share[s % NSHARE] = *q; *q = t;
			pthread_mutex_unlock(&mtx);
			break;
		case 4:
			/* a big one shrunk by realloc has its old size on record */
			if (q->p && q->n && q->n <= 2048 && n) {
				size_t m = n < q->n ? n : q->n;
				q->p = recallocarray(q->p, q->n, n, 1);
				for (size_t i = m; i < n; i++)
					if (q->p[i])
						bad = 4;
				q->n = m;
				if (check(q))
					bad = 5;
				q->n = n;
				memset(q->p, q->v, n);
				break;
			}
			/* FALLTHROUGH */
		default:
			free(q->p);
			if (s >> 30 == 3 && posix_memalign((void **)&q->p, 64, n)) {
				bad = 6;
				q->p = NULL;
			} else if (s >> 30 != 3)
				q->p = malloc(n);
			if (q->p == NULL || (uintptr_t)q->p % 16)
				bad = 7;
			q->n = n; q->v = s >> 11;
			memset(q->p, q->v, n);
		}
	}
	for (int i = 0; i < N; i++)
		free(o[i].p);
	free(o);
	return NULL;
}

/* chunks in use never overlap */
static int
cmp(const void *a, const void *b)
{
	const struct obj *x = a, *y = b;
	return x->p < y->p ? -1 : x->p > y->p;
}

static void
overlap(void)
{
	enum { N = 60000 };
	static struct obj o[N];
	uint32_t s = 5;
	int good = 1;

	for (int i = 0; i < N; i++) {
		o[i].n = rsize(&s) % 2049;
		o[i].p = malloc(o[i].n);
	}
	qsort(o, N, sizeof(o[0]), cmp);
	for (int i = 1; i < N; i++)
		if (o[i - 1].p + o[i - 1].n > o[i].p || o[i - 1].p == o[i].p)
			good = 0;
	for (int i = 0; i < N; i++)
		free(o[i].p);
	ok(good, "60000 chunks do not overlap");
}

/* f must die by SIGABRT */
static void
dies(void (*f)(void), const char *what)
{
	int st;
	pid_t p;

	fflush(stdout);
	if ((p = fork()) == 0) {
		struct rlimit r = { 0, 0 };
		setrlimit(RLIMIT_CORE, &r);
		int fd = open("/dev/null", O_WRONLY);
		dup2(fd, 2);
		f();
		_exit(0);
	}
	waitpid(p, &st, 0);
	ok(WIFSIGNALED(st) && WTERMSIG(st) == SIGABRT, what);
}

#define HIDE(p) __asm volatile("" : "+r"(p))
static void df1(void) { char *p = malloc(40); free(p); HIDE(p); free(p); }
static void df2(void)
{
	char *p = malloc(40), *q[200];
	for (int i = 0; i < 200; i++) q[i] = malloc(40);
	free(p); HIDE(p);
	for (int i = 0; i < 200; i++) free(q[i]);
	free(p);
}
static void df3(void) { char *p = malloc(9000); free(p); HIDE(p); free(p); }
static void bogus1(void) { char *p = malloc(100); p += 16; HIDE(p); free(p); }
static void bogus2(void) { char *p = malloc(100); p += 3; HIDE(p); free(p); }
static void bogus3(void) { static char b[64]; char *p = b; HIDE(p); free(p); }
static void bogus4(void) { char *p = (char *)0x7f12345670UL; HIDE(p); free(p); }
static void bogus5(void) { char *p = (char *)-16UL; HIDE(p); free(p); }
static void ra1(void) { char *p = malloc(40); free(p); HIDE(p); p = realloc(p, 45); HIDE(p); }
static void fz1(void) { char *p = malloc(40); HIDE(p); freezero(p, 4000); }
static void *freer(void *p) { free(p); return NULL; }
static void
df4(void)	/* in another thread */
{
	pthread_t t;
	char *p = malloc(40);
	pthread_create(&t, NULL, freer, p);
	pthread_join(t, NULL);
	HIDE(p);
	free(p);
}

static void *
nothing(void *a)
{
	return NULL;
}

static void *
brief(void *a)
{
	void *p[100];
	for (int i = 0; i < 100; i++)
		p[i] = malloc(16 + i * 20);
	for (int i = 0; i < 100; i++)
		free(p[i]);
	return NULL;
}

static void
forks(void)
{
	pthread_t t[4];
	int st, good = 1;

	bad = 0;
	for (long i = 0; i < 4; i++)
		pthread_create(&t[i], NULL, churn, (void *)(i + 40));
	for (int i = 0; i < 40; i++) {
		pid_t p = fork();
		if (p == 0) {
			alarm(20);
			memset(share, 0, sizeof(share));
			char *q[500];
			for (int k = 0; k < 500; k++)
				memset(q[k] = malloc(1 + k * 5), k, 1 + k * 5);
			for (int k = 0; k < 500; k++) {
				if ((unsigned char)q[k][k * 5] != (k & 255))
					_exit(1);
				free(q[k]);
			}
			pthread_t u;
			pthread_create(&u, NULL, nothing, NULL);
			pthread_join(u, NULL);
			free(malloc(100));
			_exit(0);
		}
		waitpid(p, &st, 0);
		if (st != 0)
			good = 0;
	}
	for (int i = 0; i < 4; i++)
		pthread_join(t[i], NULL);
	ok(good && !bad, "fork while 4 threads allocate");
}

static long
rss(void)
{
	struct rusage r;
	getrusage(RUSAGE_SELF, &r);
	return r.ru_maxrss;
}

static void
speed(void)
{
	static void *v[4096];
	double t;
	uint32_t s = 1;

	t = now();
	for (int i = 0; i < 1000000; i++) {
		void *p = malloc(48); HIDE(p); free(p);
	}
	printf("TIME pair %.1f ns", (now() - t) / 1e6);
	t = now();
	for (int k = 0; k < 100; k++) {
		for (int i = 0; i < 4096; i++) v[i] = malloc(32);
		for (int i = 0; i < 4096; i++) free(v[i]);
	}
	printf(", 4096 at once %.1f ns", (now() - t) / 409600);
	memset(v, 0, sizeof(v));
	t = now();
	for (int k = 0; k < 500000; k++) {
		s = s * 1664525 + 1013904223;
		void **p = &v[(s >> 8) % 4096];
		free(*p);
		*p = malloc(16 + (s >> 22) % 256);
	}
	printf(", mixed %.1f ns\n", (now() - t) / 5e5);
}

int
main(int argc, char **argv)
{
	pthread_t t[8];

	if (argc > 1) {
		speed();
		return 0;
	}
	/* a freed chunk must not be the next one every time */
	int same = 0;
	for (int i = 0; i < 2000; i++) {
		char *p = malloc(64), *q;
		uintptr_t a = (uintptr_t)p;
		free(p);
		q = malloc(64);
		same += (uintptr_t)q == a;
		free(q);
	}
	printf("%s a freed chunk came straight back %d of 2000 times\n",
	    same < 400 ? "PASS" : "FAIL", same);
	fails += same >= 400;
	errno = 77;
	free(malloc(10)); free(malloc(10000)); free(realloc(malloc(10), 3000));
	ok(errno == 77, "errno is left alone");
	overlap();
	churn((void *)99);
	ok(!bad, "one thread, contents");
	dies(df2, "double free, later");
	dies(df3, "double free, large");
	dies(bogus1, "free inside a chunk");
	dies(bogus2, "free at an odd address");
	dies(bogus3, "free of a static object");
	dies(bogus4, "free of an unmapped address");
	dies(bogus5, "free of a kernel address");
	dies(fz1, "freezero of more than there is");
	if (getenv("MALLOC_OPTIONS") == NULL) {
		/* the slow path sees these 1 time in 16, or never */
		dies(df1, "double free");
		dies(df4, "double free from another thread");
		dies(ra1, "realloc after free");
	}
	for (int k = 0; k < 3; k++) {
		for (long i = 0; i < 8; i++)
			pthread_create(&t[i], NULL, churn, (void *)(i + 1 + k * 8));
		for (int i = 0; i < 8; i++)
			pthread_join(t[i], NULL);
	}
	if (bad)
		printf("bad = %d\n", bad);
	ok(!bad, "8 threads sharing chunks, contents");
	forks();
	/* threads that come and go leave no memory behind */
	for (int i = 0; i < 100; i++) {
		pthread_create(&t[0], NULL, brief, NULL);
		pthread_join(t[0], NULL);
	}
	long a = rss();
	for (int i = 0; i < 2000; i++) {
		pthread_create(&t[0], NULL, brief, NULL);
		pthread_join(t[0], NULL);
	}
	printf("%s 2000 threads later: %ld KB more\n",
	    rss() - a < 1000 ? "PASS" : "FAIL", rss() - a);
	fails += rss() - a >= 1000;
	printf("malloctest: %d failed\n", fails);
	return fails != 0;
}
