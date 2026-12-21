/*
 * smpstress: kernel paths hit from every CPU at once, as crux unoq's [SMP]
 * rows do (that run hung the board on 2026-12-20). Each phase runs N
 * workers for a few seconds and must finish; a deadlock shows up as a
 * phase that never prints PASS.
 *
 *   smpstress [-n workers] [-s seconds] [phase...]
 *   phases: syscall faults mmap fork tfaults tmmap fds tforkfd mix
 *   (default: all)
 *
 * faults/mmap/fork run as N processes (no shared address space), tfaults
 * and tmmap as N threads of one process (one vmspace, its lock contended),
 * fds runs N threads changing one descriptor table at once (open, dup,
 * dup2 onto fds the others use, pipe, fcntl, read, close: EBADF is
 * expected and fine), tforkfd forks from them while they do;
 * mix runs every kind at the same time.
 */
#include <fcntl.h>
#include <sys/types.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <err.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int nworkers = 4;
static int secs = 3;

static double
now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void
op_syscall(void)
{
	(void)getppid();
}

/* map 1 MiB, touch every page, unmap */
static void
op_faults(void)
{
	size_t len = 1 << 20;
	char *p = mmap(NULL, len, PROT_READ | PROT_WRITE,
	    MAP_PRIVATE | MAP_ANON, -1, 0);

	if (p == MAP_FAILED)
		err(1, "mmap");
	for (size_t off = 0; off < len; off += 4096)
		p[off] = 1;
	if (munmap(p, len) == -1)
		err(1, "munmap");
}

static void
op_mmap(void)
{
	void *p = mmap(NULL, 65536, PROT_READ | PROT_WRITE,
	    MAP_PRIVATE | MAP_ANON, -1, 0);

	if (p == MAP_FAILED)
		err(1, "mmap");
	if (munmap(p, 65536) == -1)
		err(1, "munmap");
}

static void
op_fork(void)
{
	pid_t pid = fork();

	if (pid == -1)
		err(1, "fork");
	if (pid == 0)
		_exit(0);
	waitpid(pid, NULL, 0);
}

/* one table, many threads: races on purpose, only crashes count */
static void
op_fds(void)
{
	static unsigned seq;
	unsigned r = __atomic_add_fetch(&seq, 2654435761U, __ATOMIC_RELAXED);
	int fd, d, pfd[2];
	char c;

	if ((fd = open("/etc/passwd", O_RDONLY)) == -1)
		err(1, "open");
	(void)read(fd, &c, 1);
	d = dup(fd);
	(void)dup2(fd, 100 + (r >> 28));	/* shared range: others' too */
	(void)fcntl(fd, F_SETFD, FD_CLOEXEC);
	(void)fcntl(100 + ((r >> 24) & 15), F_GETFL);
	if (pipe(pfd) == 0) {
		(void)write(pfd[1], "x", 1);
		(void)read(pfd[0], &c, 1);
		close(pfd[0]);
		close(pfd[1]);
	}
	(void)close(100 + ((r >> 20) & 15));
	if (d != -1)
		close(d);
	close(fd);
}

/* fork while the other threads change the table */
static void
op_tforkfd(void)
{
	static unsigned n;

	if (__atomic_add_fetch(&n, 1, __ATOMIC_RELAXED) % 4 == 0)
		op_fork();
	else
		op_fds();
}

struct phase {
	const char *name;
	void (*op)(void);
	int threads;
};

static struct phase phases[] = {
	{ "syscall", op_syscall, 0 },
	{ "faults", op_faults, 0 },
	{ "mmap", op_mmap, 0 },
	{ "fork", op_fork, 0 },
	{ "tfaults", op_faults, 1 },
	{ "tmmap", op_mmap, 1 },
	{ "fds", op_fds, 1 },
	{ "tforkfd", op_tforkfd, 1 },
};
#define NPHASES	(sizeof(phases) / sizeof(phases[0]))

static unsigned long
loop(void (*op)(void))
{
	double end = now() + secs;
	unsigned long n = 0;

	while (now() < end) {
		op();
		n++;
	}
	return n;
}

static void *
thr(void *arg)
{
	return (void *)loop((void (*)(void))arg);
}

/* N processes; counts come back through a pipe */
static unsigned long
run_procs(void (*ops[])(void), int nops)
{
	int fd[2];
	unsigned long total = 0, n;

	if (pipe(fd) == -1)
		err(1, "pipe");
	for (int i = 0; i < nworkers; i++) {
		pid_t pid = fork();

		if (pid == -1)
			err(1, "fork");
		if (pid == 0) {
			close(fd[0]);
			n = loop(ops[i % nops]);
			write(fd[1], &n, sizeof(n));
			_exit(0);
		}
	}
	close(fd[1]);
	while (read(fd[0], &n, sizeof(n)) == sizeof(n))
		total += n;
	close(fd[0]);
	while (wait(NULL) > 0)
		;
	return total;
}

static unsigned long
run_threads(void (*op)(void))
{
	pthread_t t[64];
	unsigned long total = 0;
	void *r;
	int n = nworkers > 64 ? 64 : nworkers;

	for (int i = 0; i < n; i++)
		if ((errno = pthread_create(&t[i], NULL, thr, (void *)op)) != 0)
			err(1, "pthread_create");
	for (int i = 0; i < n; i++) {
		pthread_join(t[i], &r);
		total += (unsigned long)r;
	}
	return total;
}

/* every kind at once: processes cycling through all ops, plus threads */
static void *
mix_threads(void *arg)
{
	(void)arg;
	return (void *)(run_threads(op_faults) + run_threads(op_mmap));
}

static int
run(const char *name)
{
	double t = now();
	unsigned long n;

	if (strcmp(name, "mix") == 0) {
		void (*ops[])(void) = { op_faults, op_mmap, op_fork, op_syscall };
		pthread_t mt;
		void *r;

		if ((errno = pthread_create(&mt, NULL, mix_threads, NULL)) != 0)
			err(1, "pthread_create");
		n = run_procs(ops, 4);
		pthread_join(mt, &r);
		n += (unsigned long)r;
	} else {
		struct phase *p = NULL;

		for (size_t i = 0; i < NPHASES; i++)
			if (strcmp(phases[i].name, name) == 0)
				p = &phases[i];
		if (p == NULL) {
			fprintf(stderr, "smpstress: no phase %s\n", name);
			return 1;
		}
		if (p->threads)
			n = run_threads(p->op);
		else {
			void (*ops[])(void) = { p->op };
			n = run_procs(ops, 1);
		}
	}
	printf("PASS %-8s %d workers %lu ops in %.1f s\n", name, nworkers, n,
	    now() - t);
	fflush(stdout);
	return 0;
}

int
main(int argc, char **argv)
{
	int c, bad = 0;

	while ((c = getopt(argc, argv, "n:s:")) != -1) {
		switch (c) {
		case 'n':
			nworkers = atoi(optarg);
			break;
		case 's':
			secs = atoi(optarg);
			break;
		default:
			fprintf(stderr, "usage: smpstress [-n workers] [-s secs] "
			    "[phase...]\n");
			return 2;
		}
	}
	argc -= optind;
	argv += optind;
	setvbuf(stdout, NULL, _IONBF, 0);
	if (argc == 0) {
		for (size_t i = 0; i < NPHASES; i++)
			bad |= run(phases[i].name);
		bad |= run("mix");
	} else
		for (int i = 0; i < argc; i++)
			bad |= run(argv[i]);
	return bad;
}
