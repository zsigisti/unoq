/*
 * leaksoak: run kernel workloads in loops and look for memory that does
 * not come back (docs/leak-audit.md).
 *
 * For each workload: W warm-up iterations, snapshot A, N iterations,
 * snapshot B, N more, snapshot C.  A snapshot is the kernel's memstat
 * report (kern.memstat with call sites, taken after the kernel wrote
 * and dropped its buffer cache, MEMSTAT_DRAIN; needs root): free pages, malloc totals,
 * pool objects in use and live objects per malloc call site.  Caches
 * (buffer cache, name cache, pool and bucket slabs, TCP state) fill
 * during warm-up and then hold steady; a leak grows in BOTH rounds,
 * roughly in proportion to N.  A site or pool that grows by at least
 * N/4 in both rounds, or free pages that drop by N/4 in both rounds
 * beyond what the malloc slabs took, fails the workload.
 *
 * usage: leaksoak [-n iters] [-w warmup] [-d dir] [workload ...]
 * "create_keep" (only when named, for FFS) checks the inode cache cap.
 * "selfcheck" (run only when named) leaks a file per iteration on
 * purpose, to show the detector works; it must report LEAK.
 *   -d dir   scratch directory for the file workloads (default /tmp);
 *            point it at an FFS mount to soak FFS
 * Output: "PASS name", or "LEAK name ..." followed by "  site 0x... "
 * / "  pool ..." lines; tools/kmemsym.py-style naming of the sites is
 * done on the host by tests/leak/qemu-leak.sh.  Exit status 1 if any
 * workload leaked.
 */
#include <sys/types.h>
#include <sys/event.h>
#include <sys/ioctl.h>
#include <sys/ipc.h>
#include <sys/mman.h>
#include <sys/msg.h>
#include <sys/ptrace.h>
#include <sys/ktrace.h>
#include <sys/sem.h>
#include <sys/shm.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>
#include <util.h>

#define KERN_UNOQ_MEMSTAT	200	/* sys/sys/memstat.h */
#define MEMSTAT_SITES		0x1
#define MEMSTAT_DRAIN		0x4
#define MAXSITES		1024
#define MAXPOOLS		128

struct snap {
	long	freepg, slabpg, largeb, inuse;
	int	nsites, npools;
	unsigned long site_ra[MAXSITES];
	long	site_n[MAXSITES];
	char	pool_name[MAXPOOLS][24];
	long	pool_n[MAXPOOLS];
};

static const char *dir = "/tmp";
static char *rbuf;
static size_t rlen;

static long
field(const char *line, const char *key)
{
	const char *p = strstr(line, key);

	return p ? strtol(p + strlen(key), NULL, 0) : 0;
}

static void
snap(struct snap *s)
{
	int mib[3] = { CTL_KERN, KERN_UNOQ_MEMSTAT,
	    MEMSTAT_SITES | MEMSTAT_DRAIN };
	size_t len;
	char *line, *next;

	/* let the reaper and deferred frees run first */
	usleep(200000);
	for (;;) {
		if (sysctl(mib, 3, NULL, &len, NULL, 0) == -1)
			err(2, "kern.memstat");
		len += len / 4 + 4096;
		if (len > rlen && (rbuf = realloc(rbuf, rlen = len)) == NULL)
			err(2, NULL);
		len = rlen;
		if (sysctl(mib, 3, rbuf, &len, NULL, 0) == 0)
			break;
		if (errno != ENOMEM)
			err(2, "kern.memstat");
	}
	memset(s, 0, sizeof(*s));
	for (line = rbuf; line && *line; line = next) {
		if ((next = strchr(line, '\n')) != NULL)
			*next++ = 0;
		if (strncmp(line, "pages ", 6) == 0)
			s->freepg = field(line, " free ");
		else if (strncmp(line, "malloc ", 7) == 0) {
			s->inuse = field(line, " inuse ");
			s->largeb = field(line, " largebytes ");
			s->slabpg = field(line, " slabpages ");
		} else if (strncmp(line, "pool ", 5) == 0 &&
		    s->npools < MAXPOOLS) {
			sscanf(line + 5, "%23s", s->pool_name[s->npools]);
			s->pool_n[s->npools++] = field(line, " inuse ");
		} else if (strncmp(line, "site ", 5) == 0 &&
		    s->nsites < MAXSITES) {
			s->site_ra[s->nsites] = strtoul(line + 5, NULL, 16);
			s->site_n[s->nsites++] = field(line, " count ");
		}
	}
}

static long
site_count(const struct snap *s, unsigned long ra)
{
	for (int i = 0; i < s->nsites; i++)
		if (s->site_ra[i] == ra)
			return s->site_n[i];
	return 0;
}

static long
pool_count(const struct snap *s, const char *name)
{
	for (int i = 0; i < s->npools; i++)
		if (strcmp(s->pool_name[i], name) == 0)
			return s->pool_n[i];
	return 0;
}

/* ---------------------------------------------------------------- */

static void
waitchild(pid_t pid)
{
	int st;

	while (waitpid(pid, &st, 0) == -1)
		if (errno != EINTR)
			err(2, "waitpid");
}

static void
w_fork_exit(void)
{
	pid_t pid = fork();

	if (pid == 0)
		_exit(0);
	if (pid == -1)
		err(2, "fork");
	waitchild(pid);
}

static void
w_vfork_exec(void)
{
	pid_t pid = vfork();

	if (pid == 0) {
		execl("/usr/bin/true", "true", (char *)NULL);
		_exit(127);
	}
	if (pid == -1)
		err(2, "vfork");
	waitchild(pid);
}

static void
w_fork_exec_static(void)
{
	pid_t pid = fork();

	if (pid == 0) {
		execl("/usr/bin/true", "true", (char *)NULL);
		_exit(127);
	}
	waitchild(pid);
}

static void
w_fork_exec_dyn(void)
{
	pid_t pid = fork();

	if (pid == 0) {
		int fd = open("/dev/null", O_WRONLY);

		dup2(fd, 1);
		dup2(fd, 2);
		execl("/usr/bin/dyntest", "dyntest", (char *)NULL);
		_exit(127);
	}
	waitchild(pid);
}

/* execve error paths: missing file, not executable, bad format, EFAULT */
static void
w_exec_fail(void)
{
	pid_t pid = fork();

	if (pid == 0) {
		char *bad[] = { "x", (char *)1, NULL };

		execl("/nonexistent/x", "x", (char *)NULL);
		execl("/etc/hosts", "hosts", (char *)NULL);	/* EACCES */
		execl("/etc/rc.conf", "rc", (char *)NULL);
		execv("/usr/bin/true", bad);			/* EFAULT */
		execv((char *)1, bad);
		_exit(0);
	}
	waitchild(pid);
}

static void *
thr_nop(void *a)
{
	return a;
}

static void
w_threads(void)
{
	pthread_t t[4];

	for (int i = 0; i < 4; i++)
		if (pthread_create(&t[i], NULL, thr_nop, NULL))
			errx(2, "pthread_create");
	for (int i = 0; i < 4; i++)
		pthread_join(t[i], NULL);
}

static void *
thr_spin(void *a)
{
	for (;;)
		sched_yield();
	return a;
}

/* a process exits while its other threads still run */
static void
w_thread_exit_proc(void)
{
	pid_t pid = fork();

	if (pid == 0) {
		pthread_t t;

		for (int i = 0; i < 3; i++)
			pthread_create(&t, NULL, thr_spin, NULL);
		usleep(1000);
		exit(0);
	}
	waitchild(pid);
}

static void
w_pipe(void)
{
	int p[2];
	char b[512];

	if (pipe(p) == -1)
		err(2, "pipe");
	memset(b, 'x', sizeof(b));
	write(p[1], b, sizeof(b));
	read(p[0], b, sizeof(b));
	write(p[1], b, sizeof(b));	/* left unread at close */
	close(p[0]);
	close(p[1]);
}

static void
w_socketpair(void)
{
	int s[2];
	char b[256] = "x";

	if (socketpair(AF_UNIX, SOCK_STREAM, 0, s) == -1)
		err(2, "socketpair");
	write(s[0], b, sizeof(b));
	read(s[1], b, sizeof(b));
	write(s[1], b, sizeof(b));	/* left unread at close */
	close(s[0]);
	close(s[1]);
	if (socketpair(AF_UNIX, SOCK_DGRAM, 0, s) == -1)
		err(2, "socketpair");
	send(s[0], b, 100, 0);
	close(s[0]);
	close(s[1]);
}

static int
sendfd(int s, int fd)
{
	struct msghdr m;
	struct iovec iov;
	union {
		struct cmsghdr h;
		char b[CMSG_SPACE(sizeof(int))];
	} c;
	char x = 'f';

	memset(&m, 0, sizeof(m));
	memset(&c, 0, sizeof(c));
	iov.iov_base = &x;
	iov.iov_len = 1;
	m.msg_iov = &iov;
	m.msg_iovlen = 1;
	m.msg_control = &c;
	m.msg_controllen = sizeof(c.b);
	c.h.cmsg_len = CMSG_LEN(sizeof(int));
	c.h.cmsg_level = SOL_SOCKET;
	c.h.cmsg_type = SCM_RIGHTS;
	memcpy(CMSG_DATA(&c.h), &fd, sizeof(int));
	return sendmsg(s, &m, 0) == 1 ? 0 : -1;
}

static int
recvfd(int s)
{
	struct msghdr m;
	struct iovec iov;
	union {
		struct cmsghdr h;
		char b[CMSG_SPACE(sizeof(int))];
	} c;
	char x;
	int fd = -1;

	memset(&m, 0, sizeof(m));
	iov.iov_base = &x;
	iov.iov_len = 1;
	m.msg_iov = &iov;
	m.msg_iovlen = 1;
	m.msg_control = &c;
	m.msg_controllen = sizeof(c.b);
	if (recvmsg(s, &m, 0) != 1)
		return -1;
	if (m.msg_controllen >= CMSG_LEN(sizeof(int)))
		memcpy(&fd, CMSG_DATA(&c.h), sizeof(int));
	return fd;
}

/* SCM_RIGHTS: received, and left in flight when both ends close */
static void
w_fdpass(void)
{
	int s[2], p[2], fd;

	if (socketpair(AF_UNIX, SOCK_STREAM, 0, s) == -1 || pipe(p) == -1)
		err(2, "socketpair/pipe");
	if (sendfd(s[0], p[0]) == -1)
		err(2, "sendmsg");
	if ((fd = recvfd(s[1])) == -1)
		errx(2, "recvmsg: no fd");
	close(fd);
	sendfd(s[0], p[1]);		/* never received */
	sendfd(s[1], s[0]);		/* a socket in its own peer: a cycle */
	close(p[0]);
	close(p[1]);
	close(s[0]);
	close(s[1]);
}

static void
w_tcp(void)
{
	struct sockaddr_in sin;
	socklen_t sl = sizeof(sin);
	struct linger lg = { 1, 0 };	/* RST on close: no TIME_WAIT */
	int l, c, a, one = 1;
	char b[1024];

	memset(&sin, 0, sizeof(sin));
	sin.sin_len = sizeof(sin);
	sin.sin_family = AF_INET;
	sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if ((l = socket(AF_INET, SOCK_STREAM, 0)) == -1)
		err(2, "socket");
	setsockopt(l, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	if (bind(l, (struct sockaddr *)&sin, sizeof(sin)) == -1 ||
	    listen(l, 4) == -1 ||
	    getsockname(l, (struct sockaddr *)&sin, &sl) == -1)
		err(2, "bind/listen");
	if ((c = socket(AF_INET, SOCK_STREAM, 0)) == -1)
		err(2, "socket");
	if (connect(c, (struct sockaddr *)&sin, sizeof(sin)) == -1)
		err(2, "connect");
	if ((a = accept(l, NULL, NULL)) == -1)
		err(2, "accept");
	memset(b, 'y', sizeof(b));
	write(c, b, sizeof(b));
	read(a, b, sizeof(b));
	write(a, b, sizeof(b));		/* left unread */
	setsockopt(c, SOL_SOCKET, SO_LINGER, &lg, sizeof(lg));
	setsockopt(a, SOL_SOCKET, SO_LINGER, &lg, sizeof(lg));
	close(c);
	close(a);
	/* a connection still in the accept queue when the listener closes */
	if ((c = socket(AF_INET, SOCK_STREAM, 0)) != -1) {
		connect(c, (struct sockaddr *)&sin, sizeof(sin));
		setsockopt(c, SOL_SOCKET, SO_LINGER, &lg, sizeof(lg));
		close(l);
		close(c);
	} else
		close(l);
}

/* connect to a closed port, bind clash: error paths */
static void
w_net_errors(void)
{
	struct sockaddr_in sin;
	int s, t;

	memset(&sin, 0, sizeof(sin));
	sin.sin_len = sizeof(sin);
	sin.sin_family = AF_INET;
	sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	sin.sin_port = htons(1);
	if ((s = socket(AF_INET, SOCK_STREAM, 0)) != -1) {
		connect(s, (struct sockaddr *)&sin, sizeof(sin));
		close(s);
	}
	sin.sin_port = htons(4999);
	s = socket(AF_INET, SOCK_DGRAM, 0);
	t = socket(AF_INET, SOCK_DGRAM, 0);
	bind(s, (struct sockaddr *)&sin, sizeof(sin));
	bind(t, (struct sockaddr *)&sin, sizeof(sin));	/* EADDRINUSE */
	sendto(t, "x", 1, 0, (struct sockaddr *)1, sizeof(sin));	/* EFAULT */
	close(s);
	close(t);
	s = socket(AF_INET6, SOCK_DGRAM, 0);
	close(s);
	socket(12345, SOCK_STREAM, 0);			/* EAFNOSUPPORT */
}

static void
w_udp(void)
{
	struct sockaddr_in sin;
	socklen_t sl = sizeof(sin);
	char b[512];
	int s;

	memset(&sin, 0, sizeof(sin));
	sin.sin_len = sizeof(sin);
	sin.sin_family = AF_INET;
	sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if ((s = socket(AF_INET, SOCK_DGRAM, 0)) == -1)
		err(2, "socket");
	bind(s, (struct sockaddr *)&sin, sizeof(sin));
	getsockname(s, (struct sockaddr *)&sin, &sl);
	memset(b, 'u', sizeof(b));
	sendto(s, b, sizeof(b), 0, (struct sockaddr *)&sin, sizeof(sin));
	recv(s, b, sizeof(b), 0);
	sendto(s, b, sizeof(b), 0, (struct sockaddr *)&sin, sizeof(sin));
	close(s);			/* one datagram left queued */
}

static void
w_route_socket(void)
{
	int s = socket(AF_ROUTE, SOCK_RAW, 0);

	if (s != -1)
		close(s);
}

static void
w_pty(void)
{
	int m, s;
	char name[64], b[64] = "hello\n";

	if (openpty(&m, &s, name, NULL, NULL) == -1)
		err(2, "openpty");
	write(m, b, strlen(b));
	read(s, b, sizeof(b));
	write(s, b, 6);			/* left unread */
	close(s);
	close(m);
}

/* a child that makes the pty its controlling terminal and exits */
static void
w_pty_session(void)
{
	pid_t pid = fork();

	if (pid == 0) {
		int m, s;

		if (openpty(&m, &s, NULL, NULL, NULL) == -1)
			_exit(1);
		setsid();
		ioctl(s, TIOCSCTTY, 0);
		_exit(0);
	}
	waitchild(pid);
}

static void
w_fifo(void)
{
	char path[256];
	int r, w;

	snprintf(path, sizeof(path), "%s/leak.fifo", dir);
	unlink(path);
	if (mkfifo(path, 0600) == -1)
		err(2, "mkfifo %s", path);
	if ((r = open(path, O_RDONLY | O_NONBLOCK)) == -1 ||
	    (w = open(path, O_WRONLY)) == -1)
		err(2, "open fifo");
	write(w, "abc", 3);		/* left unread */
	close(w);
	close(r);
	unlink(path);
}

static char fbuf[65536];

static void
w_file(void)
{
	char path[256];
	int fd;

	snprintf(path, sizeof(path), "%s/leak.file", dir);
	if ((fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600)) == -1)
		err(2, "open %s", path);
	write(fd, fbuf, 8192);
	pwrite(fd, fbuf, 100, 70000);	/* a hole */
	ftruncate(fd, 3000);
	close(fd);
	unlink(path);
}

/* removed while open: the inode must go when the last fd closes */
static void
w_unlinked_open(void)
{
	char path[256];
	int fd;

	snprintf(path, sizeof(path), "%s/leak.unl", dir);
	if ((fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600)) == -1)
		err(2, "open %s", path);
	unlink(path);
	write(fd, fbuf, sizeof(fbuf));
	close(fd);
}

/* the same, with the last reference held by a mapping */
static void
w_unlinked_mmap(void)
{
	char path[256];
	void *m;
	int fd;

	snprintf(path, sizeof(path), "%s/leak.map", dir);
	if ((fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600)) == -1)
		err(2, "open %s", path);
	write(fd, fbuf, 16384);
	m = mmap(NULL, 16384, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	unlink(path);
	close(fd);
	if (m != MAP_FAILED) {
		((char *)m)[5000] = 1;
		munmap(m, 16384);
	}
}

static void
w_dirops(void)
{
	char a[256], b[256], c[256];

	snprintf(a, sizeof(a), "%s/leak.d", dir);
	snprintf(b, sizeof(b), "%s/leak.d/f", dir);
	snprintf(c, sizeof(c), "%s/leak.d/g", dir);
	mkdir(a, 0700);
	close(open(b, O_CREAT | O_WRONLY, 0600));
	rename(b, c);
	link(c, b);
	unlink(b);
	symlink("target", b);
	unlink(b);
	unlink(c);
	rmdir(a);
	open("/nonexistent/dir/x", O_RDONLY);	/* ENOENT */
	open((char *)1, O_RDONLY);		/* EFAULT */
	mkdir("/", 0700);			/* EEXIST */
}

static void
w_kqueue(void)
{
	struct kevent ev[4], out[4];
	struct timespec ts = { 0, 0 };
	int kq, p[2];
	pid_t pid;

	if ((kq = kqueue()) == -1)
		err(2, "kqueue");
	pipe(p);
	pid = fork();
	if (pid == 0) {
		usleep(1000);
		_exit(0);
	}
	EV_SET(&ev[0], p[0], EVFILT_READ, EV_ADD, 0, 0, NULL);
	EV_SET(&ev[1], p[1], EVFILT_WRITE, EV_ADD, 0, 0, NULL);
	EV_SET(&ev[2], 1, EVFILT_TIMER, EV_ADD, 0, 5, NULL);
	EV_SET(&ev[3], pid, EVFILT_PROC, EV_ADD, NOTE_EXIT, 0, NULL);
	kevent(kq, ev, 4, out, 4, &ts);
	write(p[1], "k", 1);
	kevent(kq, NULL, 0, out, 4, &ts);
	close(p[0]);		/* knote on a closed fd */
	close(p[1]);
	waitchild(pid);
	close(kq);
}

static void
w_sysv_sem(void)
{
	struct sembuf op = { 0, 1, SEM_UNDO };
	int id = semget(IPC_PRIVATE, 4, IPC_CREAT | 0600);
	pid_t pid;

	if (id == -1)
		err(2, "semget");
	semop(id, &op, 1);
	pid = fork();
	if (pid == 0) {
		semop(id, &op, 1);	/* undo record left for exit */
		_exit(0);
	}
	waitchild(pid);
	semctl(id, 0, IPC_RMID);
}

static void
w_sysv_shm(void)
{
	int id = shmget(IPC_PRIVATE, 65536, IPC_CREAT | 0600);
	char *a;
	pid_t pid;

	if (id == -1)
		err(2, "shmget");
	if ((a = shmat(id, NULL, 0)) != (void *)-1) {
		a[0] = 1;
		a[40000] = 2;
	}
	pid = fork();		/* the child inherits the attachment */
	if (pid == 0)
		_exit(0);
	waitchild(pid);
	shmctl(id, IPC_RMID, NULL);	/* still attached here */
	shmdt(a);
}

static void
w_sysv_msg(void)
{
	struct { long type; char text[200]; } m = { 1, "x" };
	int id = msgget(IPC_PRIVATE, IPC_CREAT | 0600);

	if (id == -1)
		err(2, "msgget");
	msgsnd(id, &m, sizeof(m.text), 0);
	msgrcv(id, &m, sizeof(m.text), 0, 0);
	msgsnd(id, &m, sizeof(m.text), 0);	/* left queued */
	msgctl(id, IPC_RMID, NULL);
}

static volatile sig_atomic_t nsig;

static void
onsig(int s)
{
	(void)s;
	nsig++;
}

static void
w_signals(void)
{
	struct sigaction sa;
	pid_t pid;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = onsig;
	sigaction(SIGUSR1, &sa, NULL);
	for (int i = 0; i < 20; i++)
		kill(getpid(), SIGUSR1);
	pid = fork();
	if (pid == 0) {
		for (;;)
			pause();
	}
	kill(pid, SIGSTOP);
	kill(pid, SIGCONT);
	kill(pid, SIGKILL);
	waitchild(pid);
}

static void
w_mmap(void)
{
	char path[256];
	char *a;
	int fd;

	a = mmap(NULL, 1 << 20, PROT_READ | PROT_WRITE,
	    MAP_ANON | MAP_PRIVATE, -1, 0);
	if (a == MAP_FAILED)
		err(2, "mmap");
	for (int i = 0; i < 1 << 20; i += 4096)
		a[i] = 1;
	munmap(a + 4096 * 10, 4096 * 5);	/* a hole */
	mprotect(a, 4096 * 4, PROT_READ);
	munmap(a, 1 << 20);
	snprintf(path, sizeof(path), "%s/leak.mm", dir);
	if ((fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600)) == -1)
		err(2, "open");
	write(fd, fbuf, 32768);
	a = mmap(NULL, 32768, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (a != MAP_FAILED) {
		a[100] = 1;
		munmap(a, 32768);
	}
	a = mmap(NULL, 32768, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
	if (a != MAP_FAILED) {
		a[100] = 1;
		munmap(a, 32768);
	}
	close(fd);
	unlink(path);
	mmap(NULL, 4096, PROT_READ, MAP_SHARED, 9999, 0);	/* EBADF */
}

/* copy-on-write pages shared over fork, written on both sides */
static void
w_cow_fork(void)
{
	char *a = mmap(NULL, 65536, PROT_READ | PROT_WRITE,
	    MAP_ANON | MAP_PRIVATE, -1, 0);
	pid_t pid;

	for (int i = 0; i < 65536; i += 4096)
		a[i] = 1;
	pid = fork();
	if (pid == 0) {
		for (int i = 0; i < 65536; i += 8192)
			a[i] = 2;
		_exit(0);
	}
	for (int i = 4096; i < 65536; i += 8192)
		a[i] = 3;
	waitchild(pid);
	munmap(a, 65536);
}

static void
w_ptrace(void)
{
	pid_t pid = fork();
	int st;

	if (pid == 0) {
		ptrace(PT_TRACE_ME, 0, NULL, 0);
		raise(SIGSTOP);
		_exit(0);
	}
	waitpid(pid, &st, 0);
	ptrace(PT_CONTINUE, pid, (caddr_t)1, 0);
	waitchild(pid);
}

static void
w_ktrace(void)
{
	char path[256];
	int fd;

	snprintf(path, sizeof(path), "%s/leak.kt", dir);
	if ((fd = open(path, O_CREAT | O_WRONLY | O_TRUNC, 0600)) == -1)
		err(2, "open");
	close(fd);
	if (ktrace(path, KTROP_SET, KTRFAC_SYSCALL | KTRFAC_NAMEI,
	    getpid()) == 0) {
		getpid();
		close(open("/etc/hosts", O_RDONLY));
		ktrace(path, KTROP_CLEAR, KTRFAC_SYSCALL | KTRFAC_NAMEI,
		    getpid());
	}
	unlink(path);
}

static void
w_locks(void)
{
	char path[256];
	struct flock fl = { 0, 100, 0, F_WRLCK, SEEK_SET };
	int fd;
	pid_t pid;

	snprintf(path, sizeof(path), "%s/leak.lk", dir);
	if ((fd = open(path, O_CREAT | O_RDWR, 0600)) == -1)
		err(2, "open");
	flock(fd, LOCK_EX);
	fcntl(fd, F_SETLK, &fl);
	pid = fork();
	if (pid == 0) {
		int f2 = open(path, O_RDWR);
		struct flock f = { 200, 50, 0, F_WRLCK, SEEK_SET };

		fcntl(f2, F_SETLK, &f);
		_exit(0);		/* locks dropped by exit */
	}
	waitchild(pid);
	close(fd);			/* both locks dropped by close */
	unlink(path);
}

static void
w_fds(void)
{
	int fd = open("/dev/null", O_RDWR), d[3];
	struct pollfd pf[2];
	fd_set rs;
	struct timeval tv = { 0, 0 };
	int p[2];

	d[0] = dup(fd);
	d[1] = dup2(fd, 200);
	d[2] = fcntl(fd, F_DUPFD_CLOEXEC, 300);
	pipe(p);
	pf[0].fd = p[0];
	pf[0].events = POLLIN;
	pf[1].fd = p[1];
	pf[1].events = POLLOUT;
	poll(pf, 2, 0);
	FD_ZERO(&rs);
	FD_SET(p[0], &rs);
	select(p[0] + 1, &rs, NULL, NULL, &tv);
	for (int i = 0; i < 3; i++)
		close(d[i]);
	close(fd);
	close(p[0]);
	close(p[1]);
	read(fd, fbuf, 1);			/* EBADF */
	write(1, (char *)1, 10);		/* EFAULT */
}

/* a child exits with one of everything still open */
static void
w_exit_open(void)
{
	pid_t pid = fork();

	if (pid == 0) {
		int p[2], s[2], m, sl, kq;
		char path[256];

		pipe(p);
		socketpair(AF_UNIX, SOCK_STREAM, 0, s);
		openpty(&m, &sl, NULL, NULL, NULL);
		kq = kqueue();
		socket(AF_INET, SOCK_STREAM, 0);
		socket(AF_INET, SOCK_DGRAM, 0);
		snprintf(path, sizeof(path), "%s/leak.eo", dir);
		open(path, O_CREAT | O_RDWR, 0600);
		unlink(path);
		(void)kq;
		write(p[1], "x", 1);
		write(s[0], "x", 1);
		_exit(0);
	}
	waitchild(pid);
}

static void
w_sysctl(void)
{
	int mib[2] = { CTL_KERN, KERN_PROC };
	size_t len = 0;
	char *b;

	if (sysctl(mib, 2, NULL, &len, NULL, 0) == 0 && len > 0 &&
	    (b = malloc(len)) != NULL) {
		sysctl(mib, 2, b, &len, NULL, 0);
		free(b);
	}
	mib[1] = 9999;
	sysctl(mib, 2, NULL, &len, NULL, 0);	/* EOPNOTSUPP */
}

/*
 * Files that stay: each iteration creates 32 new empty files.  On FFS
 * the in-core inodes of unused files must stay capped (a cache), not
 * grow with every file ever touched.  Meaningless on tmpfs, where the
 * nodes are the files, so it runs only when named (qemu-leak.sh does on
 * its FFS pass).
 */
static void
w_create_keep(void)
{
	static int seq;
	char path[256];

	snprintf(path, sizeof(path), "%s/keep", dir);
	mkdir(path, 0700);
	for (int i = 0; i < 32; i++) {
		snprintf(path, sizeof(path), "%s/keep/k%d", dir, seq++);
		close(open(path, O_CREAT | O_WRONLY, 0600));
	}
}

/* detector check: leaks one open file per iteration on purpose */
static void
w_selfcheck(void)
{
	(void)open("/dev/null", O_RDONLY);
}

/* ---------------------------------------------------------------- */

static const struct workload {
	const char *name;
	void (*fn)(void);
	int scale;	/* iterations are divided by this (slow ones) */
} workloads[] = {
	{ "fork_exit", w_fork_exit, 1 },
	{ "vfork_exec", w_vfork_exec, 1 },
	{ "fork_exec_static", w_fork_exec_static, 1 },
	{ "fork_exec_dyn", w_fork_exec_dyn, 4 },
	{ "exec_fail", w_exec_fail, 1 },
	{ "threads", w_threads, 1 },
	{ "thread_exit_proc", w_thread_exit_proc, 2 },
	{ "pipe", w_pipe, 1 },
	{ "socketpair", w_socketpair, 1 },
	{ "fdpass", w_fdpass, 1 },
	{ "tcp", w_tcp, 1 },
	{ "udp", w_udp, 1 },
	{ "net_errors", w_net_errors, 1 },
	{ "route_socket", w_route_socket, 1 },
	{ "pty", w_pty, 1 },
	{ "pty_session", w_pty_session, 1 },
	{ "fifo", w_fifo, 1 },
	{ "file", w_file, 1 },
	{ "unlinked_open", w_unlinked_open, 1 },
	{ "unlinked_mmap", w_unlinked_mmap, 1 },
	{ "dirops", w_dirops, 1 },
	{ "kqueue", w_kqueue, 1 },
	{ "sysv_sem", w_sysv_sem, 1 },
	{ "sysv_shm", w_sysv_shm, 1 },
	{ "sysv_msg", w_sysv_msg, 1 },
	{ "signals", w_signals, 1 },
	{ "mmap", w_mmap, 1 },
	{ "cow_fork", w_cow_fork, 1 },
	{ "ptrace", w_ptrace, 1 },
	{ "ktrace", w_ktrace, 1 },
	{ "locks", w_locks, 1 },
	{ "fds", w_fds, 1 },
	{ "exit_open", w_exit_open, 1 },
	{ "sysctl", w_sysctl, 1 },
	{ "create_keep", w_create_keep, -1 },	/* only when named */
	{ "selfcheck", w_selfcheck, -1 },	/* only when named */
};

static struct snap sa, sb, sc;

static int
run(const struct workload *w, int n, int warm)
{
	long lim, d1, d2, slab1, slab2, pg1, pg2;
	int leaked = 0, i;

	if (w->scale > 1) {
		n /= w->scale;
		warm /= w->scale;
	}
	if (n < 8)
		n = 8;
	lim = n / 4;
	for (i = 0; i < warm; i++)
		w->fn();
	snap(&sa);
	for (i = 0; i < n; i++)
		w->fn();
	snap(&sb);
	for (i = 0; i < n; i++)
		w->fn();
	snap(&sc);

	for (i = 0; i < sc.nsites; i++) {
		unsigned long ra = sc.site_ra[i];
		d1 = site_count(&sb, ra) - site_count(&sa, ra);
		d2 = sc.site_n[i] - site_count(&sb, ra);
		if (d1 >= lim && d2 >= lim) {
			if (!leaked++)
				printf("LEAK %s (n=%d)\n", w->name, n);
			printf("  site %#lx +%ld +%ld (now %ld)\n", ra, d1, d2,
			    sc.site_n[i]);
		}
	}
	for (i = 0; i < sc.npools; i++) {
		const char *pn = sc.pool_name[i];
		d1 = pool_count(&sb, pn) - pool_count(&sa, pn);
		d2 = sc.pool_n[i] - pool_count(&sb, pn);
		if (d1 >= lim && d2 >= lim) {
			if (!leaked++)
				printf("LEAK %s (n=%d)\n", w->name, n);
			printf("  pool %s +%ld +%ld (now %ld)\n", pn, d1, d2,
			    sc.pool_n[i]);
		}
	}
	/* pages gone beyond malloc's own growth (slabs, large blocks) */
	slab1 = (sb.slabpg - sa.slabpg) + (sb.largeb - sa.largeb) / 4096;
	slab2 = (sc.slabpg - sb.slabpg) + (sc.largeb - sb.largeb) / 4096;
	pg1 = (sa.freepg - sb.freepg) - slab1;
	pg2 = (sb.freepg - sc.freepg) - slab2;
	if (pg1 >= lim && pg2 >= lim) {
		if (!leaked++)
			printf("LEAK %s (n=%d)\n", w->name, n);
		printf("  pages -%ld -%ld (not malloc)\n", pg1, pg2);
	}
	if (!leaked)
		printf("PASS %s (n=%d, free pages %+ld %+ld, malloc %+ld %+ld)\n",
		    w->name, n, sb.freepg - sa.freepg, sc.freepg - sb.freepg,
		    (sb.inuse + sb.largeb) - (sa.inuse + sa.largeb),
		    (sc.inuse + sc.largeb) - (sb.inuse + sb.largeb));
	fflush(stdout);
	return leaked != 0;
}

int
main(int argc, char *argv[])
{
	int n = 200, warm = 50, ch, bad = 0, ran = 0;

	while ((ch = getopt(argc, argv, "d:n:w:")) != -1) {
		switch (ch) {
		case 'd':
			dir = optarg;
			break;
		case 'n':
			n = atoi(optarg);
			break;
		case 'w':
			warm = atoi(optarg);
			break;
		default:
			fprintf(stderr, "usage: leaksoak [-n iters] [-w warmup]"
			    " [-d dir] [workload ...]\n");
			return 2;
		}
	}
	argc -= optind;
	argv += optind;
	signal(SIGPIPE, SIG_IGN);
	for (size_t i = 0; i < sizeof(workloads) / sizeof(workloads[0]); i++) {
		int want = argc == 0 && workloads[i].scale > 0;

		for (int j = 0; j < argc; j++)
			if (strcmp(argv[j], workloads[i].name) == 0)
				want = 1;
		if (!want)
			continue;
		ran++;
		bad += run(&workloads[i], n, warm);
	}
	printf("leaksoak: %d workloads, %d leaked\n", ran, bad);
	return bad ? 1 : 0;
}
