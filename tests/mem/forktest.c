/*
 * forktest: parent and child never see each other's writes after fork,
 * whoever writes first, whatever happens to the mapping in between, and
 * MAP_SHARED memory stays shared.  The page tables behind a fork are
 * shared until one side changes them, so the cases go for that: whole and
 * partial 2 MiB blocks, chains of forks, mprotect, munmap, threads that
 * write while another one forks, children that outlive their parent.
 *
 *   forktest [seconds of the random part] [-b (timings only) | -d dir]
 */
#include <sys/mman.h>
#include <sys/wait.h>
#include <sys/types.h>
#include <sys/ptrace.h>
#include <err.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define PG	4096UL
#define MB	(1UL << 20)
static int fails;

static double
now(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

static char *
map(size_t len, int prot, int flags)
{
	char *p = mmap(NULL, len, prot, MAP_ANON | flags, -1, 0);

	if (p == MAP_FAILED)
		err(1, "mmap %zu", len);
	return p;
}

/* one word per page tells which page and who wrote it */
static void
paint(char *p, size_t len, uint64_t tag)
{
	for (size_t o = 0; o < len; o += PG)
		*(volatile uint64_t *)(p + o + (o / PG % 500) * 8) = tag ^ o;
}

static int
wrong(char *p, size_t len, uint64_t tag)
{
	int n = 0;

	for (size_t o = 0; o < len; o += PG)
		n += *(volatile uint64_t *)(p + o + (o / PG % 500) * 8) !=
		    (tag ^ o);
	return n;
}

static void
result(const char *what, int bad)
{
	printf("%s %s\n", bad ? "FAIL" : "PASS", what);
	fails += bad != 0;
}

static int
reap(pid_t pid)
{
	int st;

	return waitpid(pid, &st, 0) != pid || st != 0;
}

static void
isolation(void)
{
	size_t len = 9 * MB + 5 * PG;
	char *p = map(len, PROT_READ | PROT_WRITE, MAP_PRIVATE);
	int go[2], bad = 0;
	pid_t pid;
	char c;

	/* the child writes, the parent looks */
	paint(p, len, 1);
	if ((pid = fork()) == 0) {
		int b = wrong(p, len, 1);
		paint(p, len, 2);
		_exit(b + wrong(p, len, 2) != 0);
	}
	bad |= reap(pid) | wrong(p, len, 1);
	result("child writes stay in the child", bad);

	/* the parent writes, unmaps a part and maps it again; child looks */
	bad = 0;
	pipe(go);
	if ((pid = fork()) == 0) {
		read(go[0], &c, 1);
		_exit(wrong(p, len, 1) != 0);
	}
	paint(p, len, 3);
	munmap(p + 3 * MB, 4 * MB);
	if (mmap(p + 3 * MB, 4 * MB, PROT_READ | PROT_WRITE, MAP_ANON |
	    MAP_PRIVATE | MAP_FIXED, -1, 0) == MAP_FAILED)
		err(1, "remap");
	for (size_t o = 0; o < 4 * MB; o += PG)
		bad |= p[3 * MB + o] != 0;
	write(go[1], "x", 1);
	bad |= reap(pid) | wrong(p, 3 * MB, 3);
	result("parent writes and munmap leave the child alone", bad);

	/* a chain: every generation writes its own block */
	bad = 0;
	paint(p, len, 10);
	if ((pid = fork()) == 0) {
		for (int g = 1; g <= 6; g++) {
			pid_t q;
			paint(p + g * MB, MB, 10 + g);
			if ((q = fork()) != 0) {
				int b = reap(q);
				for (int k = 1; k <= g; k++)
					b |= wrong(p + k * MB, MB, 10 + k);
				/* what later generations wrote is not here */
				for (size_t o = (g + 1) * MB; o < 7 * MB; o += PG)
					b |= *(uint64_t *)(p + o + (o / PG %
					    500) * 8) != (10 ^ o);
				_exit(b != 0);
			}
		}
		_exit(0);
	}
	bad |= reap(pid) | wrong(p, len, 10);
	result("chain of forks", bad);
	munmap(p, len);
	close(go[0]);
	close(go[1]);
}

static void
protect(void)
{
	size_t len = 4 * MB;
	char *p = map(len, PROT_READ | PROT_WRITE, MAP_PRIVATE);
	pid_t pid;
	int bad;

	/* read-only at the time of the fork, writable afterwards */
	paint(p, len, 1);
	mprotect(p, len, PROT_READ);
	if ((pid = fork()) == 0) {
		mprotect(p, len, PROT_READ | PROT_WRITE);
		paint(p, len, 2);
		_exit(wrong(p, len, 2) != 0);
	}
	bad = reap(pid) | wrong(p, len, 1);
	result("read-only at fork, writable in the child", bad);
	mprotect(p, len, PROT_READ | PROT_WRITE);
	munmap(p, len);

	/* a write to a read-only page must still fail in a shared table */
	p = map(len, PROT_READ | PROT_WRITE, MAP_PRIVATE);
	paint(p, len, 1);
	mprotect(p + MB, PG, PROT_READ);
	if ((pid = fork()) == 0) {
		if (fork() == 0) {
			signal(SIGSEGV, SIG_DFL);
			p[MB] = 1;
			_exit(0);
		}
		int st;
		wait(&st);
		_exit(!WIFSIGNALED(st));
	}
	bad = reap(pid) | wrong(p, len, 1);
	result("read-only pages stay read-only", bad);
	munmap(p, len);
}

static void
shared(void)
{
	/* shared and private memory in the same 2 MiB */
	char *p = map(6 * MB, PROT_READ | PROT_WRITE, MAP_PRIVATE);
	char *s = mmap(p + 2 * MB + 64 * PG, 64 * PG, PROT_READ | PROT_WRITE,
	    MAP_ANON | MAP_SHARED | MAP_FIXED, -1, 0);
	pid_t pid;
	int bad;

	paint(p, 6 * MB, 1);
	if ((pid = fork()) == 0) {
		int b = wrong(p, 6 * MB, 1);
		paint(p, 6 * MB, 2);
		_exit(b != 0);
	}
	bad = reap(pid);
	/* the shared part has the child's tag (offsets from p), the rest ours */
	for (size_t o = 0; o < 6 * MB; o += PG) {
		int in = p + o >= s && p + o < s + 64 * PG;
		bad |= *(uint64_t *)(p + o + (o / PG % 500) * 8) !=
		    ((in ? 2 : 1) ^ o);
	}
	result("MAP_SHARED next to private memory", bad);
	munmap(p, 6 * MB);
}

struct thr {
	char	*p;
	int	 id;
	volatile int *stop;
	int	 bad;
};

static void *
writer(void *a)
{
	struct thr *t = a;
	uint64_t n = 1;

	/* what this thread wrote last is what it must read back */
	while (!*t->stop) {
		for (size_t o = t->id * PG; o < 4 * MB; o += 4 * PG)
			*(volatile uint64_t *)(t->p + o) = n;
		for (size_t o = t->id * PG; o < 4 * MB; o += 4 * PG)
			t->bad += *(volatile uint64_t *)(t->p + o) != n;
		n++;
	}
	return NULL;
}

static void
threads(int secs)
{
	char *p = map(4 * MB, PROT_READ | PROT_WRITE, MAP_PRIVATE);
	volatile int stop = 0;
	pthread_t th[3];
	struct thr t[3];
	double end = now() + secs;
	int bad = 0, n = 0;

	for (int i = 0; i < 3; i++) {
		t[i] = (struct thr){ p, i, &stop, 0 };
		pthread_create(&th[i], NULL, writer, &t[i]);
	}
	while (now() < end) {
		pid_t pid = fork();
		if (pid == 0) {
			/* a frozen copy: nothing here changes any more */
			uint64_t sum[2] = { 0, 0 };
			for (int k = 0; k < 2; k++) {
				for (size_t o = 0; o < 4 * MB; o += PG)
					sum[k] = sum[k] * 31 +
					    *(volatile uint64_t *)(p + o);
				usleep(500);
			}
			_exit(sum[0] != sum[1]);
		}
		bad |= reap(pid);
		n++;
	}
	stop = 1;
	for (int i = 0; i < 3; i++) {
		pthread_join(th[i], NULL);
		bad |= t[i].bad;
	}
	printf("     %d forks\n", n);
	result("threads write while another one forks", bad);
	munmap(p, 4 * MB);
}

/*
 * All threads go for the same page tables the moment a fork has shared
 * them, while children exit or write too: tables change hands under the
 * feet of the other threads' faults.
 */
#define RT	4
static pthread_barrier_t rb;
static char *rp;
static volatile int rstop, rbad;
static volatile uint64_t rtag;

static void *
racer(void *a)
{
	long id = (long)a;

	for (;;) {
		pthread_barrier_wait(&rb);
		if (rstop)
			return NULL;
		/* page k of every 4: written by thread k, last round's data */
		for (size_t o = id * PG; o < 8 * MB; o += 32 * PG) {
			volatile uint64_t *w = (uint64_t *)(rp + o);
			if (*w != ((rtag - 1) ^ o))
				rbad++;
			*w = rtag ^ o;
		}
		pthread_barrier_wait(&rb);
	}
}

static void
races(int secs)
{
	pthread_t th[RT];
	double end = now() + secs;
	int bad = 0, n = 0;

	rp = map(8 * MB, PROT_READ | PROT_WRITE, MAP_PRIVATE);
	for (size_t o = 0; o < 8 * MB; o += PG)
		*(uint64_t *)(rp + o) = o;
	pthread_barrier_init(&rb, NULL, RT + 1);
	for (long i = 0; i < RT; i++)
		pthread_create(&th[i], NULL, racer, (void *)i);
	while (now() < end) {
		uint64_t t = rtag;
		pid_t kid[2];
		for (int k = 0; k < 2; k++)
			if ((kid[k] = fork()) == 0) {
				int b = 0;
				for (size_t o = 0; k && o < 8 * MB; o += 32 * PG) {
					b |= *(uint64_t *)(rp + o) != (t ^ o);
					rp[o + PG * 9] = 1;
				}
				_exit(b);
			}
		rtag = t + 1;
		pthread_barrier_wait(&rb);
		pthread_barrier_wait(&rb);
		for (int k = 0; k < 2; k++)
			bad |= reap(kid[k]);
		n++;
	}
	rstop = 1;
	pthread_barrier_wait(&rb);
	for (int i = 0; i < RT; i++)
		pthread_join(th[i], NULL);
	printf("     %d rounds\n", n);
	result("threads race for a table after fork", bad | rbad);
	munmap(rp, 8 * MB);
}

/*
 * Private file mappings are the file cache's own pages: no way of writing
 * to them may reach the file, and they keep their data when the cache
 * moves on to other blocks.
 */
static int
filebad(int fd, size_t len, uint64_t tag)
{
	static uint64_t b[PG / 8];
	int n = 0;

	for (size_t o = 0; o < len; o += PG) {
		if (pread(fd, b, PG, o) != (ssize_t)PG)
			return 1;
		n += b[o / PG % 500] != (tag ^ o);
	}
	return n;
}

static void
files(const char *dir)
{
	size_t len = 4 * MB;
	char path[256], *w = map(len, PROT_READ | PROT_WRITE, MAP_PRIVATE);
	int fd, bad = 0, st;
	pid_t pid;

	snprintf(path, sizeof(path), "%s/forktest.dat", dir);
	if ((fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600)) == -1)
		err(1, "%s", path);
	paint(w, len, 7);
	if (write(fd, w, len) != (ssize_t)len || write(fd, "tail", 4) != 4)
		err(1, "write");

	char *p = mmap(NULL, len + PG, PROT_READ, MAP_PRIVATE, fd, 0);
	if (p == MAP_FAILED)
		err(1, "mmap file");
	bad |= wrong(p, len, 7);
	/* the rest of the last page reads as zeros */
	bad |= memcmp(p + len, "tail", 4) != 0;
	for (size_t o = 4; o < PG; o++)
		bad |= p[len + o] != 0;
	result("mapped file reads right", bad);

	/* writable only later, in a child, and by read(2) into it */
	bad = 0;
	if ((pid = fork()) == 0) {
		mprotect(p, len, PROT_READ | PROT_WRITE);
		paint(p, len / 2, 8);
		int z = open("/dev/zero", O_RDONLY);
		read(z, p + len / 2, len / 2);
		_exit(wrong(p, len / 2, 8) != 0 || p[len - PG] != 0);
	}
	bad |= reap(pid) | wrong(p, len, 7) | filebad(fd, len, 7);
	result("writes to a private mapping stay out of the file", bad);

	/* a debugger writes to a read-only page of the child */
	bad = 0;
	if ((pid = fork()) == 0) {
		ptrace(PT_TRACE_ME, 0, 0, 0);
		raise(SIGSTOP);
		_exit(p[3 * PG] != 0x55);
	}
	waitpid(pid, &st, 0);
	int v = 0x55555555;
	struct ptrace_io_desc io = { PIOD_WRITE_D, p + 3 * PG, &v, 4 };
	bad |= ptrace(PT_IO, pid, (caddr_t)&io, 0) != 0;
	ptrace(PT_CONTINUE, pid, (caddr_t)1, 0);
	bad |= reap(pid) | wrong(p, len, 7) | filebad(fd, len, 7);
	result("ptrace writes stay out of the file", bad);

	/* the file goes while mapped, its blocks and buffers get new data */
	bad = 0;
	unlink(path);
	close(fd);
	for (int r = 0; r < 6; r++) {
		if ((fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600)) == -1)
			err(1, "%s", path);
		paint(w, len, 100 + r);
		for (int k = 0; k < 4; k++)
			write(fd, w, len);
		fsync(fd);
		bad |= filebad(fd, len, 100 + r) | wrong(p, len, 7);
		close(fd);
		unlink(path);
	}
	result("mapping survives the file and its cache", bad);
	munmap(p, len + PG);
	munmap(w, len);
}

/* a family of processes forking, writing, remapping at random */
static int
family(char *p, size_t len, uint8_t *tag, int depth, uint32_t x, double end)
{
	int np = len / PG, bad = 0;
	pid_t kid[3];
	int nk = 0;

	for (int step = 0; step < 40 && now() < end; step++) {
		x = x * 1103515245 + 12345;
		int pg = (x >> 8) % np, n = 1 + (x >> 20) % 700;
		if (pg + n > np)
			n = np - pg;
		switch ((x >> 5) % 8) {
		case 0: case 1:
			if (depth < 2 && nk < 3) {
				if ((kid[nk] = fork()) == 0)
					_exit(family(p, len, tag, depth + 1,
					    x ^ getpid(), end));
				if (kid[nk] > 0)
					nk++;
			}
			break;
		case 2:
			munmap(p + pg * PG, n * PG);
			if (mmap(p + pg * PG, n * PG, PROT_READ | PROT_WRITE,
			    MAP_ANON | MAP_PRIVATE | MAP_FIXED, -1, 0) ==
			    MAP_FAILED)
				return 1;
			memset(tag + pg, 0, n);
			break;
		case 3:
			mprotect(p + pg * PG, n * PG, PROT_READ);
			for (int i = pg; i < pg + n; i++)
				bad |= p[i * PG + i % PG] != tag[i];
			mprotect(p + pg * PG, n * PG, PROT_READ | PROT_WRITE);
			break;
		default:
			for (int i = pg; i < pg + n; i++) {
				tag[i] = (x >> 11) + i;
				p[i * PG + i % PG] = tag[i];
			}
		}
	}
	for (int i = 0; i < np; i++)
		bad |= (uint8_t)p[i * PG + i % PG] != tag[i];
	while (nk > 0)
		bad |= reap(kid[--nk]);
	return bad;
}

static void
timings(void)
{
	static const int mbs[] = { 0, 16, 256 };

	for (size_t k = 0; k < 3; k++) {
		size_t len = mbs[k] * MB;
		char *p = len ? map(len, PROT_READ | PROT_WRITE,
		    MAP_PRIVATE) : NULL;
		double t, best = 1e9, wr = 0;

		t = now();
		for (size_t o = 0; o < len; o += PG)
			p[o] = 1;
		t = now() - t;
		for (int i = 0; i < 40; i++) {
			double a = now();
			pid_t pid = fork();
			if (pid == 0)
				_exit(0);
			reap(pid);
			a = now() - a;
			if (a < best)
				best = a;
		}
		double a = now();
		for (size_t o = 0; o < len; o += PG)
			p[o] = 2;
		wr = now() - a;
		printf("     %3d MiB: fork + wait %.0f us; first touch %.0f ns, "
		    "write after fork %.0f ns a page\n", mbs[k], best * 1e6,
		    len ? t * 1e9 / (len / PG) : 0,
		    len ? wr * 1e9 / (len / PG) : 0);
		if (len)
			munmap(p, len);
	}
}

int
main(int argc, char **argv)
{
	int secs = argc > 1 ? atoi(argv[1]) : 10, bad = 0;

	setvbuf(stdout, NULL, _IONBF, 0);
	timings();
	if (argc > 2 && strcmp(argv[2], "-b") == 0)
		return 0;
	isolation();
	protect();
	shared();
	files(argc > 3 ? argv[3] : access("/home", W_OK) == 0 ? "/home" : "/tmp");
	threads(secs / 2 + 1);
	races(secs / 2 + 1);
	double end = now() + secs;
	for (uint32_t r = 1; now() < end; r++) {
		size_t len = 5 * MB;
		pid_t w[4];
		for (int i = 0; i < 4; i++)
			if ((w[i] = fork()) == 0) {
				char *p = map(len, PROT_READ | PROT_WRITE,
				    MAP_PRIVATE);
				static uint8_t tag[7 * 256];
				_exit(family(p, len, tag, 0, r * 977 + i, end));
			}
		for (int i = 0; i < 4; i++)
			bad |= reap(w[i]);
	}
	result("families of processes, random changes", bad);
	printf("forktest: %d failed\n", fails);
	return fails != 0;
}
