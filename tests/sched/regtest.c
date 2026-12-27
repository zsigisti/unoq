/*
 * regtest [seconds [processes]]: do the registers that the kernel leaves in
 * the CPU for as long as it can (floating point, the thread pointer) always
 * come back?  Each process has a pattern of its own in all of them over
 * system calls that give up the CPU, sleep, fork or send a signal whose
 * handler overwrites them.
 */
#include <sys/types.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

struct regs {
	uint64_t	q[64];
	uint64_t	fpsr, fpcr, tls;
};

/*
 * All registers from in, then system call num (0: spin instead), then all of
 * them to out.  The thread pointer is libc's again at the end.  In the child
 * of a fork, too.
 */
static long
around(const struct regs *in, struct regs *out, long num, long a0, long a1)
{
	register long x0 __asm("x0") = a0;
	register long x1 __asm("x1") = a1;
	register long x8 __asm("x8") = num;
	register const struct regs *x19 __asm("x19") = in;
	register struct regs *x20 __asm("x20") = out;

	__asm volatile(
	    "mrs x21, tpidr_el0\n"
	    "ldp q0, q1, [x19, #0]\n ldp q2, q3, [x19, #32]\n"
	    "ldp q4, q5, [x19, #64]\n ldp q6, q7, [x19, #96]\n"
	    "ldp q8, q9, [x19, #128]\n ldp q10, q11, [x19, #160]\n"
	    "ldp q12, q13, [x19, #192]\n ldp q14, q15, [x19, #224]\n"
	    "ldp q16, q17, [x19, #256]\n ldp q18, q19, [x19, #288]\n"
	    "ldp q20, q21, [x19, #320]\n ldp q22, q23, [x19, #352]\n"
	    "ldp q24, q25, [x19, #384]\n ldp q26, q27, [x19, #416]\n"
	    "ldp q28, q29, [x19, #448]\n ldp q30, q31, [x19, #480]\n"
	    "ldr x22, [x19, #512]\n ldr x23, [x19, #520]\n msr fpsr, x22\n msr fpcr, x23\n"
	    "ldr x22, [x19, #528]\n msr tpidr_el0, x22\n"
	    "cbz x8, 1f\n"
	    "svc #0\n dsb nsh\n isb\n"
	    "b 3f\n"
	    "1: mov x22, #20000\n"
	    "2: subs x22, x22, #1\n b.ne 2b\n"
	    "3:\n"
	    "stp q0, q1, [x20, #0]\n stp q2, q3, [x20, #32]\n"
	    "stp q4, q5, [x20, #64]\n stp q6, q7, [x20, #96]\n"
	    "stp q8, q9, [x20, #128]\n stp q10, q11, [x20, #160]\n"
	    "stp q12, q13, [x20, #192]\n stp q14, q15, [x20, #224]\n"
	    "stp q16, q17, [x20, #256]\n stp q18, q19, [x20, #288]\n"
	    "stp q20, q21, [x20, #320]\n stp q22, q23, [x20, #352]\n"
	    "stp q24, q25, [x20, #384]\n stp q26, q27, [x20, #416]\n"
	    "stp q28, q29, [x20, #448]\n stp q30, q31, [x20, #480]\n"
	    "mrs x22, fpsr\n mrs x23, fpcr\n str x22, [x20, #512]\n"
	    "str x23, [x20, #520]\n"
	    "mrs x22, tpidr_el0\n str x22, [x20, #528]\n"
	    "msr fpcr, xzr\n"
	    "msr tpidr_el0, x21\n"
	    : "+r"(x0), "+r"(x1), "+r"(x8)
	    : "r"(x19), "r"(x20)
	    : "x2", "x3", "x4", "x5", "x6", "x7", "x9", "x10", "x11", "x12",
	    "x13", "x14", "x15", "x16", "x17", "x21", "x22", "x23", "x30",
	    "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7", "v8", "v9", "v10",
	    "v11", "v12", "v13", "v14", "v15", "v16", "v17", "v18", "v19",
	    "v20", "v21", "v22", "v23", "v24", "v25", "v26", "v27", "v28",
	    "v29", "v30", "v31", "memory", "cc");
	return x0;
}

static uint64_t seed;

static void
pattern(struct regs *r)
{
	for (int i = 0; i < 64; i++) {
		seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
		r->q[i] = seed;
	}
	r->fpsr = seed >> 60;			/* exception flags */
	r->fpcr = (seed >> 58 & 3) << 22;	/* rounding mode */
	r->tls = seed << 4;
}

static int bad;
static const char *what;

static int
same(const struct regs *a, const struct regs *b)
{
	if (memcmp(a, b, sizeof(*a)) == 0)
		return 1;
	for (int i = 0; i < 64; i++)
		if (a->q[i] != b->q[i]) {
			printf("FAIL %s: pid %d v%d is %016llx, not %016llx\n",
			    what, getpid(), i / 2, (unsigned long long)b->q[i],
			    (unsigned long long)a->q[i]);
			break;
		}
	if (a->fpsr != b->fpsr || a->fpcr != b->fpcr)
		printf("FAIL %s: pid %d fpsr %llx, not %llx; fpcr %llx, not "
		    "%llx\n", what, getpid(), (unsigned long long)b->fpsr,
		    (unsigned long long)a->fpsr, (unsigned long long)b->fpcr,
		    (unsigned long long)a->fpcr);
	if (a->tls != b->tls)
		printf("FAIL %s: pid %d thread pointer %llx, not %llx\n", what,
		    getpid(), (unsigned long long)b->tls,
		    (unsigned long long)a->tls);
	bad++;
	return 0;
}

/* No libc in here: the thread pointer is a random number. */
static void
handler(int sig)
{
	__asm volatile("movi v0.16b, #0xaa\n movi v7.16b, #0xbb\n"
	    "movi v8.16b, #0xcc\n movi v31.16b, #0xdd\n msr fpsr, xzr"
	    ::: "v0", "v7", "v8", "v31");
}

static long
worker(int n, int secs)
{
	struct timespec nap = { 0, 0 }, now, end;
	struct regs a, b;
	long rounds = 0;
	int st;

	seed = (uint64_t)getpid() * 2654435761U + (uint64_t)n;
	signal(SIGUSR1, handler);
	clock_gettime(CLOCK_MONOTONIC, &end);
	end.tv_sec += secs;
	do {
		memset(&b, 0, sizeof(b));
		pattern(&a);
		switch (rounds % 16) {
		default:
			what = "sched_yield";
			around(&a, &b, SYS_sched_yield, 0, 0);
			break;
		case 1: case 5: case 9:
			what = "no system call";
			around(&a, &b, 0, 0, 0);
			break;
		case 2: case 10:
			what = "nanosleep";
			nap.tv_nsec = 1000 + (long)(seed % 200000);
			around(&a, &b, SYS_nanosleep, (long)&nap, 0);
			break;
		case 3:
			what = "a signal";
			around(&a, &b, SYS_kill, getpid(), SIGUSR1);
			break;
		case 7:
			what = "fork";
			if (around(&a, &b, SYS_fork, 0, 0) == 0) {
				what = "a new process";
				_exit(!same(&a, &b));
			}
			if (wait(&st) == -1 || st != 0) {
				printf("FAIL child: status %x\n", st);
				bad++;
			}
			break;
		}
		same(&a, &b);
		rounds++;
		clock_gettime(CLOCK_MONOTONIC, &now);
	} while (bad == 0 && (now.tv_sec < end.tv_sec ||
	    (now.tv_sec == end.tv_sec && now.tv_nsec < end.tv_nsec)));
	return rounds;
}

int
main(int argc, char **argv)
{
	int secs = argc > 1 ? atoi(argv[1]) : 3;
	int n = argc > 2 ? atoi(argv[2]) : 10, failed = 0, st;
	long *rounds = mmap(NULL, 65536, PROT_READ | PROT_WRITE,
	    MAP_SHARED | MAP_ANON, -1, 0), sum = 0;

	setvbuf(stdout, NULL, _IOLBF, 0);
	for (int i = 0; i < n; i++)
		if (fork() == 0) {
			rounds[i] = worker(i, secs);
			exit(bad != 0);
		}
	while (wait(&st) > 0)
		if (st != 0)
			failed++;
	for (int i = 0; i < n; i++)
		sum += rounds[i];
	printf("%s regtest: %d processes, %ld rounds, %d failed\n",
	    failed ? "FAIL" : "PASS", n, sum, failed);
	return failed != 0;
}
