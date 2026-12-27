/*
 * abitest: what OpenBSD's packages need from the kernel, beyond what the
 * base programs use.  Each check was a package that failed.
 *
 *   /dev/fd/N, /dev/stdin		pkg_add, shells' <(...)
 *   issetugid(2)			programs started by su and doas
 *   W^X, and the wxneeded mark		node, java, erlang
 *   setproctitle(3) in KERN_PROC_ARGS	rcctl check (nginx, redis)
 *   KERN_PROC_ENV, long arguments	ps -e, java's command line
 *   kern.cp_time2, hw.diskstats, ...	htop, btop (hw.sensors must end)
 *   AT_HWCAP				openssl and other CPU dispatch
 *
 * abitest-wx is the same program linked with -z wxneeded.
 */
#include <sys/types.h>
#include <sys/time.h>
#include <sys/disk.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/sched.h>
#include <sys/stat.h>
#include <sys/sensors.h>
#include <sys/sysctl.h>
#include <sys/vmmeter.h>
#include <sys/wait.h>
#include <uvm/uvmexp.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <unistd.h>

static int passed, failed;

#define CHECK(name, cond, ...) do {					\
	if (cond) {							\
		printf("PASS %s\n", name);				\
		passed++;						\
	} else {							\
		printf("FAIL %s: ", name);				\
		printf(__VA_ARGS__);					\
		printf("\n");						\
		failed++;						\
	}								\
	fflush(stdout);							\
} while (0)

static int
wx(void)
{
	void *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE | PROT_EXEC,
	    MAP_PRIVATE | MAP_ANON, -1, 0);
	unsigned int *w = p;

	if (p == MAP_FAILED)
		return errno;
	w[0] = 0x528000e0;	/* mov w0, #7 */
	w[1] = 0xd65f03c0;	/* ret */
	__builtin___clear_cache((char *)w, (char *)(w + 2));
	return ((int (*)(void))p)() == 7 ? 0 : -1;
}

/* argv or environment of pid as one line; how many through *np */
static char *
args(pid_t pid, int what, int *np)
{
	static char buf[128 * 1024], out[64 * 1024];
	int mib[4] = { CTL_KERN, KERN_PROC_ARGS, pid, what };
	size_t len = sizeof(buf);
	char **v = (char **)buf;

	out[0] = 0;
	*np = 0;
	if (sysctl(mib, 4, buf, &len, NULL, 0) == -1)
		return out;
	for (; *v != NULL; v++, (*np)++) {
		if (*np)
			strlcat(out, " ", sizeof(out));
		strlcat(out, *v, sizeof(out));
	}
	return out;
}

static void
devfd(void)
{
	int p[2], fd;
	char path[32], c[8];
	struct stat a, b;

	pipe(p);
	write(p[1], "abc", 3);
	snprintf(path, sizeof(path), "/dev/fd/%d", p[0]);
	fd = open(path, O_RDONLY);
	CHECK("/dev/fd/N of a pipe", fd != -1 && read(fd, c, 8) == 3,
	    "fd %d errno %d", fd, errno);
	CHECK("... the same object", fstat(p[0], &a) == 0 &&
	    fstat(fd, &b) == 0 && a.st_ino == b.st_ino, "differs");
	close(fd);
	close(p[0]);
	close(p[1]);
	fd = open(path, O_RDONLY);
	CHECK("... closed: EBADF", fd == -1 && errno == EBADF,
	    "%d errno %d", fd, errno);
	fd = open("/dev/stdout", O_WRONLY);
	CHECK("/dev/stdout", fd != -1, "errno %d", errno);
	close(fd);
}

static void
titles(void)
{
	char big[2000], *av[] = { NULL, "20", NULL }, *s;
	char *ev[] = { "ABITEST=yes", "B=2", NULL };
	int p[2], n, st;
	pid_t pid;

	pipe(p);
	if ((pid = fork()) == 0) {
		setproctitle("a title %d", 42);
		write(p[1], "x", 1);
		pause();
		_exit(0);
	}
	read(p[0], big, 1);
	s = args(pid, KERN_PROC_ARGV, &n);
	CHECK("setproctitle", n == 1 && strstr(s, ": a title 42") != NULL,
	    "%d \"%s\"", n, s);
	kill(pid, SIGKILL);
	waitpid(pid, &st, 0);
	memset(big, 'v', sizeof(big) - 1);
	big[sizeof(big) - 1] = 0;
	av[0] = big;
	if ((pid = fork()) == 0) {
		execve("/bin/sleep", av, ev);
		_exit(1);
	}
	usleep(300000);
	s = args(pid, KERN_PROC_ARGV, &n);
	CHECK("2000 byte arguments", n == 2 && strlen(s) == strlen(big) + 3,
	    "%d args, %zu bytes", n, strlen(s));
	s = args(pid, KERN_PROC_ENV, &n);
	CHECK("another process's environment", n == 2 &&
	    strcmp(s, "ABITEST=yes B=2") == 0, "%d \"%s\"", n, s);
	kill(pid, SIGKILL);
	waitpid(pid, &st, 0);
	s = args(1, KERN_PROC_ARGV, &n);
	CHECK("init's arguments", n >= 1 && strstr(s, "init") != NULL,
	    "%d \"%s\"", n, s);
}

static int
get(int a, int b, void *p, size_t len)
{
	int mib[2] = { a, b };

	return sysctl(mib, 2, p, &len, NULL, 0);
}

static void
numbers(void)
{
	int mib[3] = { CTL_KERN, KERN_CPTIME2, 0 }, n = 0, v;
	uint64_t t[CPUSTATES], sum = 0;
	size_t len = sizeof(t);
	struct diskstats ds[8];
	struct uvmexp ux;
	char names[512];
	unsigned long cap = 0;

	if (sysctl(mib, 3, t, &len, NULL, 0) == 0)
		for (int i = 0; i < CPUSTATES; i++)
			sum += t[i];
	CHECK("kern.cp_time2", sum > 0, "errno %d", errno);
	CHECK("hw.disknames, diskcount, diskstats",
	    get(CTL_HW, HW_DISKNAMES, names, sizeof(names)) == 0 &&
	    get(CTL_HW, HW_DISKCOUNT, &n, sizeof(n)) == 0 && n > 0 && n <= 8 &&
	    get(CTL_HW, HW_DISKSTATS, ds, n * sizeof(*ds)) == 0 &&
	    strncmp(names, ds[0].ds_name, strlen(ds[0].ds_name)) == 0,
	    "%d disks, \"%s\", errno %d", n, names, errno);
	{
		int sm[3] = { CTL_HW, HW_SENSORS, 1000 };
		char sd[256];

		len = sizeof(sd);
		CHECK("hw.sensors ends", sysctl(sm, 3, sd, &len, NULL, 0) ==
		    -1 && errno == ENOENT, "errno %d", errno);
		/* the board's temperatures; QEMU has none */
		int tm[5] = { CTL_HW, HW_SENSORS, 0, SENSOR_TEMP, 0 };
		struct sensor sn;
		int bad = 0;

		for (;; tm[4]++) {
			len = sizeof(sn);
			if (sysctl(tm, 5, &sn, &len, NULL, 0) == -1)
				break;
			if (sn.value < 253150000 || sn.value > 398150000)
				bad++;
		}
		CHECK("hw.sensors temperatures", errno == ENOENT && bad == 0,
		    "%d of %d out of -20..125 C, errno %d", bad, tm[4], errno);
	}
	{
		struct clockinfo ci;
		struct forkstat fk[2];
		struct uvmexp u2;
		uint64_t c, irqs = 0;
		int im[4] = { CTL_KERN, KERN_INTRCNT, KERN_INTRCNT_CNT }, n = 0;
		size_t l;

		CHECK("kern.clockrate", get(CTL_KERN, KERN_CLOCKRATE, &ci,
		    sizeof(ci)) == 0 && ci.hz > 0 && ci.stathz > 0 &&
		    ci.tick == 1000000 / ci.hz, "hz %d tick %d errno %d",
		    ci.hz, ci.tick, errno);
		get(CTL_KERN, KERN_FORKSTAT, &fk[0], sizeof(fk[0]));
		for (int i = 0; i < 5; i++)
			if (fork() == 0)
				_exit(0);
			else
				wait(NULL);
		get(CTL_KERN, KERN_FORKSTAT, &fk[1], sizeof(fk[1]));
		CHECK("kern.forkstat", fk[1].cntfork - fk[0].cntfork >= 5 &&
		    fk[1].sizfork > fk[0].sizfork, "%u forks for 5",
		    fk[1].cntfork - fk[0].cntfork);
		for (; ; im[3] = ++n) {
			l = sizeof(c);
			if (sysctl(im, 4, &c, &l, NULL, 0) == -1)
				break;
			irqs += c;
		}
		get(CTL_VM, VM_UVMEXP, &ux, sizeof(ux));
		for (int i = 0; i < 1000; i++)
			getppid();
		get(CTL_VM, VM_UVMEXP, &u2, sizeof(u2));
		CHECK("vmstat counters", n >= 2 && irqs > 0 &&
		    u2.syscalls - ux.syscalls >= 1000 && ux.faults > 0 &&
		    ux.swtch > 0 && (uint64_t)ux.intrs >= irqs,
		    "%d interrupt sources, %d system calls for 1000", n,
		    u2.syscalls - ux.syscalls);
	}
	{
		struct rusage r[3];
		int st;

		getrusage(RUSAGE_SELF, &r[0]);
		for (int i = 0; i < 20; i++)
			usleep(1000);
		char *m = mmap(NULL, 1 << 20, PROT_READ | PROT_WRITE,
		    MAP_PRIVATE | MAP_ANON, -1, 0);
		for (int i = 0; i < 1 << 20; i += 4096)
			m[i] = 1;
		munmap(m, 1 << 20);
		getrusage(RUSAGE_SELF, &r[1]);
		CHECK("rusage counts", r[1].ru_nvcsw - r[0].ru_nvcsw >= 20 &&
		    r[1].ru_minflt > r[0].ru_minflt, "%ld waits, %ld faults",
		    r[1].ru_nvcsw - r[0].ru_nvcsw,
		    r[1].ru_minflt - r[0].ru_minflt);
		getrusage(RUSAGE_CHILDREN, &r[0]);
		if (fork() == 0) {
			for (int i = 0; i < 10; i++)
				usleep(1000);
			_exit(0);
		}
		wait4(-1, &st, 0, &r[1]);
		getrusage(RUSAGE_CHILDREN, &r[2]);
		CHECK("rusage of a child", r[1].ru_nvcsw >= 10 &&
		    r[2].ru_nvcsw - r[0].ru_nvcsw == r[1].ru_nvcsw,
		    "%ld waits, %ld added", r[1].ru_nvcsw,
		    r[2].ru_nvcsw - r[0].ru_nvcsw);
	}
	v = 0;
	CHECK("kern.nprocs", get(CTL_KERN, KERN_NPROCS, &v, sizeof(v)) == 0 &&
	    v > 1, "%d", v);
	CHECK("vm.uvmexp adds up", get(CTL_VM, VM_UVMEXP, &ux,
	    sizeof(ux)) == 0 && ux.wired > 0 &&
	    ux.active + ux.wired + ux.free <= ux.npages + 256,
	    "active %d wired %d free %d of %d", ux.active, ux.wired, ux.free,
	    ux.npages);
	CHECK("AT_HWCAP", elf_aux_info(AT_HWCAP, &cap, sizeof(cap)) == 0 &&
	    (cap & 3) == 3, "%#lx", cap);
}

int
main(int argc, char **argv)
{
	int r, st;

	if (argc > 1 && strcmp(argv[1], "wx") == 0)
		return wx();
	if (argc > 1 && strcmp(argv[1], "sugid") == 0)
		return issetugid();
	devfd();
	r = wx();
	CHECK("W^X", r == ENOTSUP, "%d", r);
	if (fork() == 0) {
		execl("/usr/bin/abitest-wx", "abitest-wx", "wx", NULL);
		_exit(99);
	}
	wait(&st);
	CHECK("wxneeded program", st == 0, "status %#x", st);
	if (getuid() == 0) {
		if (fork() == 0) {
			setresgid(32767, 32767, 32767);
			setresuid(32767, 32767, 32767);
			execl("/usr/bin/abitest", "abitest", "sugid", NULL);
			_exit(99);
		}
		wait(&st);
		CHECK("not set-id after su", st == 0, "status %#x", st);
	}
	titles();
	numbers();
	printf("abitest: %d passed, %d failed\n", passed, failed);
	return failed != 0;
}
