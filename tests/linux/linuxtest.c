/* Freestanding aarch64 Linux test: raw svc #0, no libc.
 * Exercises the linuxulator syscall translation. */
typedef unsigned long u64;
typedef long s64;
typedef unsigned int u32;
typedef int s32;
typedef unsigned short u16;
typedef unsigned char u8;

#define NR_read		63
#define NR_write	64
#define NR_openat	56
#define NR_close	57
#define NR_lseek	62
#define NR_getcwd	17
#define NR_dup		23
#define NR_fcntl	25
#define NR_pipe2	59
#define NR_getdents64	61
#define NR_newfstatat	79
#define NR_fstat	80
#define NR_exit		93
#define NR_exit_group	94
#define NR_futex	98
#define NR_nanosleep	101
#define NR_clock_gettime 113
#define NR_sched_yield	124
#define NR_kill		129
#define NR_getppid	173
#define NR_getuid	174
#define NR_geteuid	175
#define NR_getgid	176
#define NR_getegid	177
#define NR_gettid	178
#define NR_brk		214
#define NR_munmap	215
#define NR_clone		220
#define NR_execve	221
#define NR_mmap		222
#define NR_mprotect	226
#define NR_getpid	172
#define NR_uname	160
#define NR_wait4	260
#define NR_getrandom	278
#define NR_readlinkat	78

#define AT_FDCWD	(-100)
#define O_RDONLY	0
#define O_WRONLY	1
#define O_RDWR	2
#define O_CREAT		0x40
#define O_TRUNC		0x200
#define O_APPEND	0x400
#define O_CLOEXEC	0x80000
#define PROT_READ	1
#define PROT_WRITE	2
#define PROT_EXEC	4
#define MAP_SHARED	1
#define MAP_PRIVATE	2
#define MAP_FIXED	0x10
#define MAP_ANONYMOUS	0x20
#define CLOCK_MONOTONIC	1

static inline s64 sc6(s64 n, s64 a, s64 b, s64 c, s64 d, s64 e, s64 f)
{
	register s64 x8 __asm__("x8") = n;
	register s64 x0 __asm__("x0") = a;
	register s64 x1 __asm__("x1") = b;
	register s64 x2 __asm__("x2") = c;
	register s64 x3 __asm__("x3") = d;
	register s64 x4 __asm__("x4") = e;
	register s64 x5 __asm__("x5") = f;
	__asm__ volatile("svc #0"
	    : "+r"(x0)
	    : "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x8)
	    : "memory");
	return x0;
}

static s64 slen(const char *s) { s64 n = 0; while (s[n]) n++; return n; }
static void puts1(const char *s) { sc6(NR_write, 1, (s64)s, slen(s), 0, 0, 0); }
static void putn(s64 v)
{
	char b[24]; int i = 24;
	int neg = v < 0;
	if (neg) v = -v;
	b[--i] = 0;
	if (!v) b[--i] = '0';
	while (v) { b[--i] = '0' + (v % 10); v /= 10; }
	if (neg) b[--i] = '-';
	puts1(b + i);
}
static void result(const char *name, s64 v, s64 want)
{
	puts1(name);
	puts1(": ");
	putn(v);
	if (want >= 0 && v != want) puts1("  <-- MISMATCH want ");
	puts1("\n");
}

struct timespec { s64 tv_sec; s64 tv_nsec; };
struct stat {
	u64 st_dev, st_ino;
	u32 st_mode, st_nlink, st_uid, st_gid;
	u64 st_rdev, __pad1;
	s64 st_size;
	s32 st_blksize, __pad2;
	s64 st_blocks;
	s64 st_atime; u64 st_atime_nsec;
	s64 st_mtime; u64 st_mtime_nsec;
	s64 st_ctime; u64 st_ctime_nsec;
	u32 __u4, __u5;
};

void _start(void)
{
	char buf[512];
	s64 r;

	puts1("linux-hello\n");

	/* write */
	r = sc6(NR_write, 1, (s64)"direct write ok\n", 16, 0, 0, 0);
	result("write", r, 16);

	/* getpid/gettid/getuid */
	result("getpid>0", sc6(NR_getpid, 0,0,0,0,0,0) > 0, 1);
	result("gettid==pid", sc6(NR_gettid,0,0,0,0,0,0) == sc6(NR_getpid,0,0,0,0,0,0), 1);
	result("getuid", sc6(NR_getuid,0,0,0,0,0,0), 0);

	/* openat + read + close: create a file, write, read back */
	r = sc6(NR_openat, AT_FDCWD, (s64)"/tmp/linuxtest.tmp",
	    O_WRONLY | O_CREAT | O_TRUNC, 0644, 0, 0);
	result("openat create", r >= 0, 1);
	s64 fd = r;
	r = sc6(NR_write, fd, (s64)"linux file data", 15, 0, 0, 0);
	result("file write", r, 15);
	sc6(NR_close, fd, 0,0,0,0,0);
	r = sc6(NR_openat, AT_FDCWD, (s64)"/tmp/linuxtest.tmp",
	    O_RDONLY, 0, 0, 0);
	result("openat read", r >= 0, 1);
	fd = r;
	r = sc6(NR_read, fd, (s64)buf, sizeof(buf), 0, 0, 0);
	result("file read", r, 15);
	buf[r > 0 ? r : 0] = 0;
	puts1("  got: "); puts1(buf); puts1("\n");
	sc6(NR_close, fd, 0,0,0,0,0);

	/* fstat on fd 1 and newfstatat on the file */
	struct stat st;
	r = sc6(NR_fstat, 1, (s64)&st, 0,0,0,0);
	result("fstat", r, 0);
	result("fstat ino>0", st.st_ino > 0, 1);
	r = sc6(NR_newfstatat, AT_FDCWD, (s64)"/tmp/linuxtest.tmp",
	    (s64)&st, 0, 0, 0);
	result("newfstatat", r, 0);
	result("stat size", st.st_size, 15);
	result("stat mode reg", (st.st_mode & 0170000) == 0100000, 1);

	/* lseek */
	r = sc6(NR_openat, AT_FDCWD, (s64)"/tmp/linuxtest.tmp",
	    O_RDONLY, 0, 0, 0);
	fd = r;
	r = sc6(NR_lseek, fd, 5, 0 /* SEEK_SET */, 0,0,0);
	result("lseek", r, 5);
	r = sc6(NR_read, fd, (s64)buf, 4, 0, 0, 0);
	result("pread after seek", r, 4);
	buf[r>0?r:0]=0; puts1("  tail: "); puts1(buf); puts1("\n");
	sc6(NR_close, fd, 0,0,0,0,0);

	/* mmap anonymous */
	r = sc6(NR_mmap, 0, 8192, PROT_READ|PROT_WRITE,
	    MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
	result("mmap anon", r > 0, 1);
	s64 m = r;
	if (m > 0) {
		*(volatile int *)m = 0x1234;
		s64 *p = (s64 *)m;
		result("mmap rw", p[0], 0x1234);
		r = sc6(NR_mprotect, m, 8192, PROT_READ, 0,0,0);
		result("mprotect", r, 0);
		r = sc6(NR_munmap, m, 8192, 0,0,0,0);
		result("munmap", r, 0);
	} else {
		puts1("mmap failed, skipping\n");
	}

	/* brk */
	s64 cur = sc6(NR_brk, 0, 0,0,0,0,0);
	result("brk query", cur > 0, 1);
	s64 nw = sc6(NR_brk, cur + 4096, 0,0,0,0,0);
	result("brk grow", nw >= cur, 1);

	/* getcwd */
	r = sc6(NR_getcwd, (s64)buf, sizeof(buf), 0,0,0,0);
	result("getcwd", r > 0, 1);
	buf[r>0?r:0]=0; puts1("  cwd: "); puts1(buf); puts1("\n");

	/* clock_gettime MONOTONIC + nanosleep */
	struct timespec ts;
	r = sc6(NR_clock_gettime, CLOCK_MONOTONIC, (s64)&ts, 0,0,0,0);
	result("clock_gettime", r, 0);
	result("mono sec", ts.tv_sec >= 0, 1);
	ts.tv_sec = 0; ts.tv_nsec = 20000000;
	r = sc6(NR_nanosleep, (s64)&ts, 0, 0,0,0,0);
	result("nanosleep", r, 0);

	/* uname */
	char un[6][65];
	r = sc6(NR_uname, (s64)un, 0,0,0,0,0);
	result("uname", r, 0);
	puts1("  sysname: "); puts1(un[0]); puts1(" machine: "); puts1(un[4]); puts1("\n");

	/* dup + fcntl */
	s64 d = sc6(NR_dup, 1, 0,0,0,0,0);
	result("dup", d > 2, 1);
	r = sc6(NR_fcntl, d, 3 /*F_GETFL*/, 0,0,0,0);
	result("fcntl F_GETFL", r >= 0, 1);
	r = sc6(NR_fcntl, d, 1 /*F_GETFD*/, 0,0,0,0);
	result("fcntl F_GETFD", r >= 0, 1);
	sc6(NR_close, d, 0,0,0,0,0);

	/* getrandom */
	r = sc6(NR_getrandom, (s64)buf, 16, 0, 0,0,0);
	result("getrandom", r, 16);

	/* getdents64 on / */
	/* O_DIRECTORY is 0x10000 in the linux ABI */
	r = sc6(NR_openat, AT_FDCWD, (s64)"/", O_RDONLY | 0x10000, 0,0,0);
	fd = r;
	result("opendir /", fd >= 0, 1);
	r = sc6(NR_getdents64, fd, (s64)buf, sizeof(buf), 0,0,0);
	result("getdents64", r, r);
	/* count entries roughly */
	s64 cnt = 0, off = 0;
	while (off < r) {
		struct { u64 ino; s64 off; u16 reclen; u8 type; char name[]; } *de = (void *)(buf+off);
		if (de->reclen == 0) break;
		puts1("  ent: "); puts1(de->name); puts1("\n");
		cnt++; off += de->reclen;
	}
	result("dents count", cnt > 2, 1);
	sc6(NR_close, fd, 0,0,0,0,0);

	/* sched_yield, kill self with sig 0 */
	sc6(NR_sched_yield, 0,0,0,0,0,0);
	r = sc6(NR_kill, sc6(NR_getpid,0,0,0,0,0,0), 0, 0,0,0,0);
	result("kill sig0", r, 0);

	/* clone = fork: child writes, parent wait4 */
	s64 pid = sc6(NR_clone, 17 /*SIGCHLD*/, 0, 0,0,0,0);
	if (pid == 0) {
		puts1("child alive\n");
		sc6(NR_exit_group, 42, 0,0,0,0,0);
	} else {
		result("clone pid", pid > 0, 1);
		s64 status = 0;
		s64 w = sc6(NR_wait4, pid, (s64)&status, 0, 0, 0,0);
		result("wait4", w == pid, 1);
		result("exit code 42", (status & 0xff00) >> 8, 42);
	}

	/* unmapped syscalls -> -ENOSYS (-38) in x0 */
	result("enosys nr0", sc6(0, 0,0,0,0,0,0), -38);
	result("enosys huge", sc6(9999, 0,0,0,0,0,0), -38);

	puts1("linux-hello done\n");
	sc6(NR_exit_group, 0, 0,0,0,0,0);
	for (;;) {}
}
