/*
 * glocktest: the syscalls that run without the giant lock, under SMP.
 *
 *   glocktest stress [secs]          correctness checks, PASS/FAIL lines
 *   glocktest bench [threads] [secs] calls/s and giant-lock contention for
 *                                    each lock-free syscall and a locked one
 *
 * stress runs every check with all CPUs busy: lock-free syscalls whose
 * copyout faults (fresh, COW and bad pages), credential changes by
 * another thread, settimeofday racing clock_gettime, sched_yield storms
 * next to fork/mmap churn.  A watchdog alarm turns a hang into a FAIL.
 */
#include <sys/types.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <err.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "../../sys/sys/glockstat.h"

static int npass, nfail;
#define CHECK(name, cond, ...) do {					\
	if (cond) { npass++; printf("PASS %s\n", name); }		\
	else { nfail++; printf("FAIL %s: ", name); printf(__VA_ARGS__);	\
	    printf(" (errno %d)\n", errno); }				\
} while (0)

static atomic_int stop;
static int ncpu = 4;
static int secs = 5;

static int
glockstat(struct glockstat *s)
{
	int mib[2] = { CTL_KERN, KERN_GLOCKSTAT };
	size_t len = sizeof(*s);

	if (sysctl(mib, 2, s, &len, NULL, 0) == -1 || len != sizeof(*s) ||
	    s->gs_version != GLOCKSTAT_VERSION)
		return -1;
	return 0;
}

static uint64_t
nsnow(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000000000ULL + ts.tv_nsec;
}

static void
run_threads(int n, void *(*fn)(void *), void *arg, int runsecs)
{
	pthread_t t[64];

	atomic_store(&stop, 0);
	for (int i = 0; i < n; i++)
		if (pthread_create(&t[i], NULL, fn, arg))
			err(1, "pthread_create");
	if (runsecs)
		sleep(runsecs);
	atomic_store(&stop, 1);
	for (int i = 0; i < n; i++)
		pthread_join(t[i], NULL);
}

/* ---- stress: identity syscalls stay per thread ---- */

static atomic_int idbad;

/* raw OpenBSD syscalls: "svc 0; dsb nsh; isb", the kernel returns past the dsb */
static uint64_t
rawsys1(uint64_t num, uint64_t a0)
{
	register uint64_t x8 __asm("x8") = num, x0 __asm("x0") = a0;

	__asm volatile("svc 0\n\tdsb nsh\n\tisb"
	    : "+r"(x0) : "r"(x8) : "x1", "memory", "cc");
	return x0;
}

static uint64_t
tpidr(void)
{
	uint64_t v;

	__asm volatile("mrs %0, tpidr_el0" : "=r"(v));
	return v;
}

static void *
id_worker(void *arg)
{
	pid_t pid = getpid(), tid = getthrid();
	uint64_t mine = tpidr();

	(void)arg;
	while (!atomic_load(&stop)) {
		if (getpid() != pid || getthrid() != tid)
			atomic_fetch_add(&idbad, 1);
		/* the TCB is per thread: set it, yield the CPU, read it back */
		rawsys1(SYS___set_tcb, mine);
		sched_yield();
		if (rawsys1(SYS___get_tcb, 0) != mine || tpidr() != mine)
			atomic_fetch_add(&idbad, 1);
	}
	return NULL;
}

/* ---- stress: fork/mmap churn on the locked side ---- */

static void *
churn_worker(void *arg)
{
	(void)arg;
	while (!atomic_load(&stop)) {
		char *m = mmap(NULL, 65536, PROT_READ | PROT_WRITE,
		    MAP_ANON | MAP_PRIVATE, -1, 0);
		if (m != MAP_FAILED) {
			memset(m, 0x5a, 65536);
			munmap(m, 65536);
		}
		pid_t c = fork();
		if (c == 0)
			_exit(getpid() == getppid() ? 1 : 0);
		if (c > 0)
			waitpid(c, NULL, 0);
	}
	return NULL;
}

/* ---- stress: copyout faults in lock-free syscalls ---- */

/* failures by kind: fresh page, read-only page, PROT_NONE page */
static atomic_int faultbad[3];

static void *
fault_worker(void *arg)
{
	long pg = sysconf(_SC_PAGESIZE);
	/* never accessible and never reused by another thread's mmap */
	char *none = mmap(NULL, pg, PROT_NONE, MAP_ANON | MAP_PRIVATE, -1, 0);

	(void)arg;
	while (!atomic_load(&stop)) {
		/* fresh pages: the copyout's write fault happens at EL1 */
		char *m = mmap(NULL, 4 * pg, PROT_READ | PROT_WRITE,
		    MAP_ANON | MAP_PRIVATE, -1, 0);
		if (m == MAP_FAILED)
			continue;
		struct timespec *ts = (void *)(m + pg - 8);	/* straddles */
		struct timeval *tv = (void *)(m + 2 * pg + 16);
		struct timespec ref;
		clock_gettime(CLOCK_MONOTONIC, &ref);
		if (clock_gettime(CLOCK_MONOTONIC, ts) != 0 ||
		    ts->tv_sec < ref.tv_sec)
			atomic_fetch_add(&faultbad[0], 1);
		if (gettimeofday(tv, NULL) != 0 || tv->tv_sec < 1000000000)
			atomic_fetch_add(&faultbad[0], 1);
		/* read-only page: EFAULT, not a panic or a hang */
		if (mprotect(m + 3 * pg, pg, PROT_READ) == 0 &&
		    (clock_gettime(CLOCK_REALTIME, (void *)(m + 3 * pg)) != -1 ||
		    errno != EFAULT))
			atomic_fetch_add(&faultbad[1], 1);
		munmap(m, 4 * pg);
		if (none != MAP_FAILED &&
		    (clock_gettime(CLOCK_REALTIME, (void *)none) != -1 ||
		    errno != EFAULT))
			atomic_fetch_add(&faultbad[2], 1);
	}
	if (none != MAP_FAILED)
		munmap(none, pg);
	return NULL;
}

/* COW: a lock-free copyout in the child must not leak to the parent */
static void
cow_check(void)
{
	long pg = sysconf(_SC_PAGESIZE);
	int bad = 0, why = 0;

	/* the sentinel is negative: no clock reading can equal it */
	for (int i = 0; i < 200 && !bad; i++) {
		struct timespec *ts = mmap(NULL, pg, PROT_READ | PROT_WRITE,
		    MAP_ANON | MAP_PRIVATE, -1, 0);
		if (ts == MAP_FAILED) {
			bad = 1;
			break;
		}
		ts->tv_sec = -42;
		ts->tv_nsec = 42;
		pid_t c = fork();
		if (c == 0) {
			if (clock_gettime(CLOCK_MONOTONIC, ts) != 0)
				_exit(1);
			_exit(ts->tv_sec < 0 ? 2 : 0);
		}
		int st = 0;
		if (c < 0 || waitpid(c, &st, 0) != c)
			why = 3;
		else if (!WIFEXITED(st) || WEXITSTATUS(st) != 0)
			why = 10 + WEXITSTATUS(st);
		else if (ts->tv_sec != -42 || ts->tv_nsec != 42)
			why = 4;
		bad = why != 0;
		munmap(ts, pg);
	}
	CHECK("cow-copyout", !bad, "reason %d (3 fork/wait, 11 child call "
	    "failed, 12 child saw no write, 4 parent's copy changed)", why);
}

/* ---- stress: another thread changes the credentials ---- */

static atomic_int cred_phase;	/* 0 run, 1 expect 1000, 2 expect 0 */
static atomic_int cred_seen;

static void *
cred_worker(void *arg)
{
	(void)arg;
	while (!atomic_load(&stop)) {
		uid_t e = geteuid();
		int ph = atomic_load(&cred_phase);
		if (ph == 1 && e == 1000)
			atomic_store(&cred_seen, 1);
		if (ph == 2 && e == 0)
			atomic_store(&cred_seen, 2);
	}
	return NULL;
}

static void
cred_check(void)
{
	pthread_t t;
	uint64_t end;

	if (getuid() != 0) {
		printf("SKIP cred-refresh: not root\n");
		return;
	}
	atomic_store(&stop, 0);
	pthread_create(&t, NULL, cred_worker, NULL);
	atomic_store(&cred_phase, 1);
	if (seteuid(1000) != 0)
		err(1, "seteuid");
	for (end = nsnow() + 2000000000ULL; nsnow() < end &&
	    atomic_load(&cred_seen) != 1; )
		;
	int saw1 = atomic_load(&cred_seen) == 1;
	atomic_store(&cred_phase, 2);
	if (seteuid(0) != 0)
		err(1, "seteuid back");
	for (end = nsnow() + 2000000000ULL; nsnow() < end &&
	    atomic_load(&cred_seen) != 2; )
		;
	int saw2 = atomic_load(&cred_seen) == 2;
	atomic_store(&stop, 1);
	pthread_join(t, NULL);
	CHECK("cred-refresh", saw1 && saw2,
	    "other thread's geteuid saw 1000: %d, back to 0: %d", saw1, saw2);
}

/* ---- stress: settimeofday racing clock_gettime ---- */

/*
 * The setter flips the clock between two settings 1.5 s apart, so the
 * realtime-monotonic offset a reader sees must be one of two values.  A
 * read that mixes the seconds of one boot time with the nanoseconds of
 * the other lands 0.5 s or 1 s off either: that is a torn read.
 */
static long long off0;		/* offset of setting A, ns */
static atomic_int torn, nread;

static long long
offset_now(void)
{
	struct timespec m1, r, m2;

	for (;;) {
		clock_gettime(CLOCK_MONOTONIC, &m1);
		clock_gettime(CLOCK_REALTIME, &r);
		clock_gettime(CLOCK_MONOTONIC, &m2);
		if ((m2.tv_sec - m1.tv_sec) * 1000000000LL +
		    (m2.tv_nsec - m1.tv_nsec) < 5000000)	/* not preempted */
			break;
	}
	return (r.tv_sec - m1.tv_sec) * 1000000000LL +
	    (r.tv_nsec - m1.tv_nsec);
}

static void *
time_reader(void *arg)
{
	(void)arg;
	while (!atomic_load(&stop)) {
		long long d = offset_now() - off0;
		if (d < 0)
			d = -d;
		/* setting A, or setting B = A + 1.5 s; slack for preemption */
		if (d > 60000000LL && (d < 1440000000LL || d > 1560000000LL))
			atomic_fetch_add(&torn, 1);
		atomic_fetch_add(&nread, 1);
	}
	return NULL;
}

static void
set_offset(long long off)
{
	struct timespec m;
	struct timeval tv;
	long long r;

	clock_gettime(CLOCK_MONOTONIC, &m);
	r = m.tv_sec * 1000000000LL + m.tv_nsec + off;
	tv.tv_sec = r / 1000000000LL;
	tv.tv_usec = (r % 1000000000LL) / 1000;
	settimeofday(&tv, NULL);
}

static void *
time_setter(void *arg)
{
	(void)arg;
	for (int i = 0; !atomic_load(&stop); i++) {
		set_offset(off0 + (i & 1 ? 1500000000LL : 0));
		sched_yield();
	}
	set_offset(off0);
	return NULL;
}

static void
time_check(void)
{
	pthread_t t[17];
	int n = ncpu > 1 ? ncpu - 1 : 1;

	if (getuid() != 0) {
		printf("SKIP settime-race: not root\n");
		return;
	}
	off0 = offset_now();
	atomic_store(&stop, 0);
	for (int i = 0; i < n; i++)
		pthread_create(&t[i], NULL, time_reader, NULL);
	pthread_create(&t[n], NULL, time_setter, NULL);
	sleep(secs);
	atomic_store(&stop, 1);
	for (int i = 0; i <= n; i++)
		pthread_join(t[i], NULL);
	long long d = offset_now() - off0;
	CHECK("settime-race", atomic_load(&torn) == 0 &&
	    d < 60000000LL && d > -60000000LL,
	    "%d torn of %d reads, clock restored to %lld ns off",
	    atomic_load(&torn), atomic_load(&nread), d);
}

static void
alarm_hang(int sig)
{
	(void)sig;
	static const char m[] = "FAIL watchdog: stress did not finish\n";
	write(1, m, sizeof(m) - 1);
	_exit(2);
}

static int
stress(void)
{
	pthread_t t[32];
	int n = 0;
	struct glockstat a, b;
	int have = glockstat(&a) == 0;

	signal(SIGALRM, alarm_hang);
	alarm(secs * 4 + 60);

	/* identity + faults + yield storms against fork/mmap churn */
	atomic_store(&stop, 0);
	for (int i = 0; i < ncpu; i++)
		pthread_create(&t[n++], NULL, id_worker, NULL);
	for (int i = 0; i < ncpu; i++)
		pthread_create(&t[n++], NULL, fault_worker, NULL);
	for (int i = 0; i < 2; i++)
		pthread_create(&t[n++], NULL, churn_worker, NULL);
	sleep(secs);
	atomic_store(&stop, 1);
	for (int i = 0; i < n; i++)
		pthread_join(t[i], NULL);
	CHECK("identity", atomic_load(&idbad) == 0,
	    "%d wrong getpid/getthrid/__get_tcb results", atomic_load(&idbad));
	CHECK("copyout-fault-fresh", atomic_load(&faultbad[0]) == 0,
	    "%d bad results copying out to fresh pages",
	    atomic_load(&faultbad[0]));
	CHECK("copyout-fault-readonly", atomic_load(&faultbad[1]) == 0,
	    "%d copyouts to a read-only page did not fail with EFAULT",
	    atomic_load(&faultbad[1]));
	CHECK("copyout-fault-none", atomic_load(&faultbad[2]) == 0,
	    "%d copyouts to a PROT_NONE page did not fail with EFAULT",
	    atomic_load(&faultbad[2]));
	cow_check();
	cred_check();
	time_check();
	if (have && glockstat(&b) == 0)
		printf("info: %llu syscalls without the giant lock, %llu with "
		    "it during stress\n",
		    (unsigned long long)(b.gs_sys_unlocked - a.gs_sys_unlocked),
		    (unsigned long long)(b.gs_sys_locked - a.gs_sys_locked));
	alarm(0);
	printf("glocktest: %d passed, %d failed\n", npass, nfail);
	return nfail != 0;
}

/* ---- bench ---- */

enum { B_GETPID, B_GETTHRID, B_CLOCK, B_GTOD, B_YIELD, B_GETPPID, B_N };
static const char *const bname[B_N] = {
	"getpid", "getthrid", "clock_gettime", "gettimeofday", "sched_yield",
	"getppid(locked)"
};
static int bkind;
static atomic_ullong bcount;

static void *
bench_worker(void *arg)
{
	unsigned long long n = 0;
	struct timespec ts;
	struct timeval tv;

	(void)arg;
	while (!atomic_load(&stop)) {
		for (int i = 0; i < 64; i++) {
			switch (bkind) {
			case B_GETPID: getpid(); break;
			case B_GETTHRID: getthrid(); break;
			case B_CLOCK: clock_gettime(CLOCK_MONOTONIC, &ts); break;
			case B_GTOD: gettimeofday(&tv, NULL); break;
			case B_YIELD: sched_yield(); break;
			case B_GETPPID: getppid(); break;
			}
		}
		n += 64;
	}
	atomic_fetch_add(&bcount, n);
	return NULL;
}

static int
bench(int nthr)
{
	struct glockstat a, b;
	int have = glockstat(&a) == 0;

	int mib[2] = { CTL_KERN, KERN_SYSCALL_NOLOCK }, on = -1;
	size_t len = sizeof(on);

	if (!have)
		printf("(no kern.%d: kernel without giant-lock statistics)\n",
		    KERN_GLOCKSTAT);
	if (sysctl(mib, 2, &on, &len, NULL, 0) == 0)
		printf("lock-free syscalls: %s\n", on ? "on" : "off");
	printf("%-16s %4s %12s %12s %10s %8s %10s\n", "syscall", "thr",
	    "calls/s", "unlocked", "contended", "cont%", "maxspin_us");
	for (bkind = 0; bkind < B_N; bkind++) {
		int counts[] = { 1, nthr };
		for (int k = 0; k < 2; k++) {
			if (k == 1 && nthr == 1)
				break;
			atomic_store(&bcount, 0);
			if (have) {
				/* reset (root) so maxspin is this run's */
				int mib[2] = { CTL_KERN, KERN_GLOCKSTAT };
				size_t len = sizeof(a);
				int one = 1;
				sysctl(mib, 2, &a, &len, &one, sizeof(one));
				glockstat(&a);
			}
			uint64_t t0 = nsnow();
			run_threads(counts[k], bench_worker, NULL, secs);
			uint64_t dt = nsnow() - t0;
			double rate = (double)atomic_load(&bcount) * 1e9 / dt;
			if (have && glockstat(&b) == 0) {
				unsigned long long acq = b.gs_acquire - a.gs_acquire;
				unsigned long long con = b.gs_contended -
				    a.gs_contended;
				printf("%-16s %4d %12.0f %12llu %10llu %7.2f%% "
				    "%10.0f\n", bname[bkind], counts[k], rate,
				    (unsigned long long)(b.gs_sys_unlocked -
				    a.gs_sys_unlocked), con,
				    acq ? 100.0 * con / acq : 0,
				    (double)b.gs_spin_max * 1e6 / b.gs_freq);
			} else
				printf("%-16s %4d %12.0f\n", bname[bkind],
				    counts[k], rate);
		}
	}
	return 0;
}

int
main(int argc, char **argv)
{
	int mib[2] = { CTL_HW, HW_NCPU };
	size_t len = sizeof(ncpu);

	setvbuf(stdout, NULL, _IOLBF, 0);
	sysctl(mib, 2, &ncpu, &len, NULL, 0);
	if (ncpu < 1 || ncpu > 16)
		ncpu = 4;
	if (argc >= 2 && strcmp(argv[1], "stress") == 0) {
		if (argc >= 3)
			secs = atoi(argv[2]);
		return stress();
	}
	if (argc >= 2 && strcmp(argv[1], "bench") == 0) {
		int nthr = argc >= 3 ? atoi(argv[2]) : ncpu;
		if (argc >= 4)
			secs = atoi(argv[3]);
		if (nthr < 1 || nthr > 64)
			nthr = ncpu;
		return bench(nthr);
	}
	fprintf(stderr, "usage: glocktest stress [secs] | bench [threads] "
	    "[secs]\n");
	return 1;
}
