/*
 * Freestanding smoke test used as /sbin/init before libc exists.
 * Raw OpenBSD-ABI syscalls; exercises write, fork, wait4, pipe2,
 * execve, getpid, signals and a COW check.
 */
typedef unsigned long u64;

static long
sc(long n, long a, long b, long c, long d, long e, long f)
{
	register long x8 __asm("x8") = n;
	register long x0 __asm("x0") = a;
	register long x1 __asm("x1") = b;
	register long x2 __asm("x2") = c;
	register long x3 __asm("x3") = d;
	register long x4 __asm("x4") = e;
	register long x5 __asm("x5") = f;
	long err;
	__asm volatile("svc #0\n\tdsb nsh\n\tisb\n\tcset %1, cs"
	    : "+r"(x0), "=r"(err)
	    : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5)
	    : "memory", "cc");
	return err ? -x0 : x0;
}

#define SYS_exit	1
#define SYS_fork	2
#define SYS_read	3
#define SYS_write	4
#define SYS_open	5
#define SYS_close	6
#define SYS_getpid	20
#define SYS_kill	122
#define SYS_wait4	11
#define SYS_pipe2	101
#define SYS_execve	59
#define SYS_sigaction	46
#define SYS_mmap	49
#define SYS_getdents	99

static u64 slen(const char *s) { u64 n = 0; while (s[n]) n++; return n; }
static void puts_(const char *s) { sc(SYS_write, 1, (long)s, slen(s), 0, 0, 0); }

static void
putnum(long v)
{
	char b[24];
	int i = 23;
	int neg = v < 0;
	if (neg)
		v = -v;
	b[i] = 0;
	do {
		b[--i] = '0' + v % 10;
		v /= 10;
	} while (v);
	if (neg)
		b[--i] = '-';
	puts_(b + i);
}

static volatile int got_sig;

static void
handler(int sig)
{
	got_sig = sig;
}

struct sigaction_ {
	void (*h)(int);
	unsigned mask;
	int flags;
};

static int shared = 42;

void
_start(void)
{
	long fd, pid, st;
	int fds[2];
	char buf[64];

	fd = sc(SYS_open, (long)"/dev/console", 2, 0, 0, 0, 0);
	sc(SYS_open, (long)"/dev/console", 2, 0, 0, 0, 0);
	sc(SYS_open, (long)"/dev/console", 2, 0, 0, 0, 0);
	puts_("\n[raw] hello from user space, pid ");
	putnum(sc(SYS_getpid, 0, 0, 0, 0, 0, 0));
	puts_(" (console fd ");
	putnum(fd);
	puts_(")\n");

	/* fork + COW + wait */
	pid = sc(SYS_fork, 0, 0, 0, 0, 0, 0);
	if (pid == 0) {
		shared = 7;
		puts_("[raw] child: pid ");
		putnum(sc(SYS_getpid, 0, 0, 0, 0, 0, 0));
		puts_(", shared=");
		putnum(shared);
		puts_("\n");
		sc(SYS_exit, 3, 0, 0, 0, 0, 0);
	}
	sc(SYS_wait4, pid, (long)&st, 0, 0, 0, 0);
	puts_("[raw] parent: child exit status ");
	putnum((st >> 8) & 0xff);
	puts_(", shared still ");
	putnum(shared);
	puts_(shared == 42 ? " (COW ok)\n" : " (COW BROKEN)\n");

	/* pipe */
	sc(SYS_pipe2, (long)fds, 0, 0, 0, 0, 0);
	pid = sc(SYS_fork, 0, 0, 0, 0, 0, 0);
	if (pid == 0) {
		sc(SYS_close, fds[0], 0, 0, 0, 0, 0);
		sc(SYS_write, fds[1], (long)"through the pipe", 16, 0, 0, 0);
		sc(SYS_exit, 0, 0, 0, 0, 0, 0);
	}
	sc(SYS_close, fds[1], 0, 0, 0, 0, 0);
	long n = sc(SYS_read, fds[0], (long)buf, sizeof(buf) - 1, 0, 0, 0);
	buf[n > 0 ? n : 0] = 0;
	puts_("[raw] pipe: \"");
	puts_(buf);
	puts_("\"\n");
	sc(SYS_wait4, pid, (long)&st, 0, 0, 0, 0);

	/* signal handler */
	struct sigaction_ sa = { handler, 0, 0 };
	sc(SYS_sigaction, 30 /* SIGUSR1 */, (long)&sa, 0, 0, 0, 0);
	sc(SYS_kill, sc(SYS_getpid, 0, 0, 0, 0, 0, 0), 30, 0, 0, 0, 0);
	puts_("[raw] signal handler ran: ");
	puts_(got_sig == 30 ? "yes\n" : "NO\n");

	/* anonymous mmap */
	char *m = (char *)sc(SYS_mmap, 0, 8192, 3, 0x1002 /* ANON|PRIVATE */,
	    -1, 0);
	m[0] = 'o';
	m[4097] = 'k';
	puts_("[raw] mmap: ");
	char t[4] = { m[0], m[4097], '\n', 0 };
	puts_(t);

	/* segfault in a child is contained */
	pid = sc(SYS_fork, 0, 0, 0, 0, 0, 0);
	if (pid == 0) {
		*(volatile int *)8 = 1;
		sc(SYS_exit, 0, 0, 0, 0, 0, 0);
	}
	sc(SYS_wait4, pid, (long)&st, 0, 0, 0, 0);
	puts_("[raw] faulting child killed by signal ");
	putnum(st & 0x7f);
	puts_("\n[raw] all done; echo mode (type, ^D ends)\n");

	for (;;) {
		n = sc(SYS_read, 0, (long)buf, sizeof(buf), 0, 0, 0);
		if (n <= 0)
			break;
		puts_("got: ");
		sc(SYS_write, 1, (long)buf, n, 0, 0, 0);
	}
	puts_("[raw] EOF, idling\n");
	for (;;)
		sc(SYS_read, 0, (long)buf, 1, 0, 0, 0);
}
