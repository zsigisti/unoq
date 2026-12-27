/*
 * kqtest: kqueue(2)/kevent(2) on every file type and filter unoq has.
 * Self-checking: one "PASS name" or "FAIL name: why" line per check and
 * a final "kqtest: N passed, M failed".
 */
#include <sys/types.h>
#include <stdint.h>
#include <sys/event.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <util.h>

static int npass, nfail;

#define CHECK(name, cond, ...) do {					\
	if (cond) { npass++; printf("PASS %s\n", name); }		\
	else { nfail++; printf("FAIL %s: ", name); printf(__VA_ARGS__);	\
	    printf(" (errno %d)\n", errno); }				\
} while (0)

/* wait up to ms for events; returns count */
static int
wait_ev(int kq, struct kevent *ev, int n, int ms)
{
	struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };
	return kevent(kq, NULL, 0, ev, n, &ts);
}

static int
add(int kq, uintptr_t id, short filt, u_short flags, u_int fflags,
    int64_t data)
{
	struct kevent kev;
	EV_SET(&kev, id, filt, flags, fflags, data, NULL);
	return kevent(kq, &kev, 1, NULL, 0, NULL);
}

static void
t_pipe(void)
{
	int kq = kqueue(), p[2];
	struct kevent ev;
	char buf[8];

	pipe(p);
	CHECK("pipe.add", add(kq, p[0], EVFILT_READ, EV_ADD, 0, 0) == 0,
	    "EV_ADD read");
	CHECK("pipe.empty", wait_ev(kq, &ev, 1, 50) == 0, "event on empty pipe");
	write(p[1], "abc", 3);
	CHECK("pipe.read", wait_ev(kq, &ev, 1, 500) == 1 && ev.ident ==
	    (uintptr_t)p[0] && ev.data == 3, "data %lld", (long long)ev.data);
	read(p[0], buf, 3);
	CHECK("pipe.drained", wait_ev(kq, &ev, 1, 50) == 0, "still ready");
	add(kq, p[1], EVFILT_WRITE, EV_ADD, 0, 0);
	CHECK("pipe.write", wait_ev(kq, &ev, 1, 500) == 1 &&
	    ev.filter == EVFILT_WRITE && ev.data > 0, "no write event");
	add(kq, p[1], EVFILT_WRITE, EV_DELETE, 0, 0);
	close(p[1]);
	CHECK("pipe.eof", wait_ev(kq, &ev, 1, 500) == 1 &&
	    (ev.flags & EV_EOF), "flags %#x", ev.flags);
	close(p[0]);
	close(kq);
}

static void
t_socket(void)
{
	int kq = kqueue(), s[2];
	struct kevent ev;

	socketpair(AF_UNIX, SOCK_STREAM, 0, s);
	add(kq, s[0], EVFILT_READ, EV_ADD, 0, 0);
	write(s[1], "hello", 5);
	CHECK("socket.read", wait_ev(kq, &ev, 1, 500) == 1 && ev.data == 5,
	    "data %lld", (long long)ev.data);
	close(s[1]);
	char b[8];
	read(s[0], b, 5);
	CHECK("socket.eof", wait_ev(kq, &ev, 1, 500) == 1 &&
	    (ev.flags & EV_EOF), "no EOF");
	close(s[0]);
	close(kq);
}

static void
t_timer(void)
{
	int kq = kqueue();
	struct kevent ev;
	struct timeval a, b;

	gettimeofday(&a, NULL);
	add(kq, 1, EVFILT_TIMER, EV_ADD | EV_ONESHOT, 0, 100);	/* ms */
	int n = wait_ev(kq, &ev, 1, 2000);
	gettimeofday(&b, NULL);
	long ms = (b.tv_sec - a.tv_sec) * 1000 + (b.tv_usec - a.tv_usec) / 1000;
	CHECK("timer.oneshot", n == 1 && ev.filter == EVFILT_TIMER &&
	    ms >= 90 && ms < 600, "n %d after %ld ms", n, ms);
	add(kq, 2, EVFILT_TIMER, EV_ADD, 0, 20);
	usleep(250000);
	n = wait_ev(kq, &ev, 1, 500);
	CHECK("timer.periodic", n == 1 && ev.data >= 5, "n %d count %lld", n,
	    (long long)ev.data);
	close(kq);
}

static void
t_signal(void)
{
	int kq = kqueue();
	struct kevent ev;

	signal(SIGUSR1, SIG_IGN);
	add(kq, SIGUSR1, EVFILT_SIGNAL, EV_ADD, 0, 0);
	kill(getpid(), SIGUSR1);
	kill(getpid(), SIGUSR1);
	CHECK("signal.ignored", wait_ev(kq, &ev, 1, 500) == 1 &&
	    ev.ident == SIGUSR1 && ev.data == 2, "data %lld",
	    (long long)ev.data);
	close(kq);
}

static void
t_proc(void)
{
	int kq = kqueue(), st;
	struct kevent ev;
	int p[2];
	char c;

	pipe(p);
	pid_t pid = fork();
	if (pid == 0) {
		read(p[0], &c, 1);	/* wait until the parent watches */
		_exit(7);
	}
	CHECK("proc.add", add(kq, pid, EVFILT_PROC, EV_ADD, NOTE_EXIT, 0) == 0,
	    "EV_ADD");
	write(p[1], "x", 1);
	int n = wait_ev(kq, &ev, 1, 2000);
	CHECK("proc.exit", n == 1 && ev.ident == (uintptr_t)pid &&
	    (ev.fflags & NOTE_EXIT) && WIFEXITED(ev.data) &&
	    WEXITSTATUS(ev.data) == 7, "n %d fflags %#x data %#llx", n,
	    ev.fflags, (long long)ev.data);
	waitpid(pid, &st, 0);

	/* NOTE_FORK on ourselves */
	add(kq, getpid(), EVFILT_PROC, EV_ADD | EV_CLEAR, NOTE_FORK, 0);
	pid = fork();
	if (pid == 0)
		_exit(0);
	n = wait_ev(kq, &ev, 1, 2000);
	CHECK("proc.fork", n == 1 && (ev.fflags & NOTE_FORK), "n %d", n);
	waitpid(pid, &st, 0);
	close(p[0]); close(p[1]);
	close(kq);
}

static void
t_vnode(void)
{
	const char *f = "/tmp/kqtest.f", *g = "/tmp/kqtest.g";
	int kq = kqueue(), fd;
	struct kevent ev;

	unlink(f); unlink(g);
	fd = open(f, O_RDWR | O_CREAT, 0644);
	add(kq, fd, EVFILT_VNODE, EV_ADD | EV_CLEAR,
	    NOTE_WRITE | NOTE_EXTEND | NOTE_ATTRIB | NOTE_RENAME | NOTE_DELETE,
	    0);
	int wfd = open(f, O_WRONLY | O_APPEND);
	write(wfd, "data", 4);
	CHECK("vnode.write", wait_ev(kq, &ev, 1, 500) == 1 &&
	    (ev.fflags & NOTE_WRITE) && (ev.fflags & NOTE_EXTEND),
	    "fflags %#x", ev.fflags);
	chmod(f, 0600);
	CHECK("vnode.attrib", wait_ev(kq, &ev, 1, 500) == 1 &&
	    (ev.fflags & NOTE_ATTRIB), "fflags %#x", ev.fflags);
	rename(f, g);
	CHECK("vnode.rename", wait_ev(kq, &ev, 1, 500) == 1 &&
	    (ev.fflags & NOTE_RENAME), "fflags %#x", ev.fflags);
	unlink(g);
	CHECK("vnode.delete", wait_ev(kq, &ev, 1, 500) == 1 &&
	    (ev.fflags & NOTE_DELETE), "fflags %#x", ev.fflags);

	/* EVFILT_READ on a regular file: bytes left */
	add(kq, fd, EVFILT_VNODE, EV_DELETE, 0, 0);
	lseek(fd, 1, SEEK_SET);
	add(kq, fd, EVFILT_READ, EV_ADD, 0, 0);
	CHECK("vnode.read", wait_ev(kq, &ev, 1, 500) == 1 && ev.data == 3,
	    "data %lld", (long long)ev.data);
	close(wfd);
	close(fd);
	close(kq);
}

static void
t_user(void)
{
	int kq = kqueue();
	struct kevent ev;

	add(kq, 42, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0);
	CHECK("user.idle", wait_ev(kq, &ev, 1, 50) == 0, "fired early");
	add(kq, 42, EVFILT_USER, 0, NOTE_TRIGGER, 0);
	CHECK("user.trigger", wait_ev(kq, &ev, 1, 500) == 1 && ev.ident == 42,
	    "no trigger");
	close(kq);
}

static void
t_fifo(void)
{
	const char *f = "/tmp/kqtest.fifo";
	int kq = kqueue();
	struct kevent ev;

	unlink(f);
	mkfifo(f, 0600);
	int r = open(f, O_RDONLY | O_NONBLOCK);
	int w = open(f, O_WRONLY | O_NONBLOCK);
	CHECK("fifo.add", add(kq, r, EVFILT_READ, EV_ADD, 0, 0) == 0, "EV_ADD");
	CHECK("fifo.empty", wait_ev(kq, &ev, 1, 50) == 0, "early event");
	write(w, "zz", 2);
	CHECK("fifo.read", wait_ev(kq, &ev, 1, 500) == 1 && ev.data == 2,
	    "data %lld", (long long)ev.data);
	close(w); close(r); unlink(f);
	close(kq);
}

static void
t_pty(void)
{
	int kq = kqueue(), m, s;
	struct kevent ev;

	if (openpty(&m, &s, NULL, NULL, NULL) != 0) {
		CHECK("pty.open", 0, "openpty");
		return;
	}
	CHECK("pty.add", add(kq, m, EVFILT_READ, EV_ADD, 0, 0) == 0, "EV_ADD");
	write(s, "out\n", 4);
	CHECK("pty.master.read", wait_ev(kq, &ev, 1, 1000) == 1, "no event");
	add(kq, m, EVFILT_READ, EV_DELETE, 0, 0);
	add(kq, s, EVFILT_READ, EV_ADD, 0, 0);
	write(m, "in\n", 3);
	CHECK("pty.slave.read", wait_ev(kq, &ev, 1, 1000) == 1 &&
	    ev.ident == (uintptr_t)s, "no event");
	close(s); close(m);
	close(kq);
}

static void
t_devnull_and_close(void)
{
	int kq = kqueue();
	struct kevent ev;
	int fd = open("/dev/null", O_RDONLY);

	CHECK("dev.null", add(kq, fd, EVFILT_READ, EV_ADD, 0, 0) == 0 &&
	    wait_ev(kq, &ev, 1, 200) == 1, "no event");
	close(fd);	/* the knote must go with the descriptor */
	CHECK("close.drops", wait_ev(kq, &ev, 1, 50) == 0, "stale knote");
	errno = 0;
	CHECK("badfd", add(kq, 999, EVFILT_READ, EV_ADD, 0, 0) == -1 &&
	    errno == EBADF, "accepted fd 999");

	/* poll on a kqueue nothing is registered with: no event, no crash */
	struct pollfd pfd = { .fd = kq, .events = POLLIN };
	CHECK("kq.poll", poll(&pfd, 1, 10) == 0, "revents %x", pfd.revents);
	close(kq);
}

static int
cmpns(const void *a, const void *b)
{
	int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;

	return x < y ? -1 : x > y;
}

/* How late a 2 ms wait ends: a kevent() like a nanosleep(), not a tick more */
static void
t_exact(void)
{
	struct timespec ts = { 0, 2000000 }, a, b;
	int64_t late[2][101];
	struct kevent ev;
	int kq = kqueue();

	for (int i = 0; i < 101; i++)
		for (int k = 0; k < 2; k++) {
			clock_gettime(CLOCK_MONOTONIC, &a);
			if (k)
				kevent(kq, NULL, 0, &ev, 1, &ts);
			else
				nanosleep(&ts, NULL);
			clock_gettime(CLOCK_MONOTONIC, &b);
			late[k][i] = (b.tv_sec - a.tv_sec) * 1000000000LL +
			    b.tv_nsec - a.tv_nsec - 2000000;
		}
	qsort(late[0], 101, sizeof(late[0][0]), cmpns);
	qsort(late[1], 101, sizeof(late[1][0]), cmpns);
	CHECK("timeout.exact", late[1][0] >= 0 &&
	    late[1][50] < late[0][50] + 400000, "kevent %lld ns late, "
	    "nanosleep %lld", (long long)late[1][50], (long long)late[0][50]);
	close(kq);
}

/* A child gets no kqueue: it would point into the parent's table */
static void
t_fork(void)
{
	int kq = kqueue(), st = -1;
	pid_t pid = fork();

	if (pid == 0)
		_exit(fcntl(kq, F_GETFD) == -1 && errno == EBADF ? 0 : 1);
	waitpid(pid, &st, 0);
	CHECK("fork.not_inherited", st == 0, "child status %#x", st);
	CHECK("fork.parent_keeps", fcntl(kq, F_GETFD) != -1, "lost");
	close(kq);
}

/* poll(2) on a kqueue: waits while there is no event, returns when one comes */
static void
t_poll(void)
{
	int kq = kqueue(), pp[2];
	struct pollfd pfd = { kq, POLLIN, 0 };
	struct timespec a, b;
	pid_t pid;

	pipe(pp);
	add(kq, pp[0], EVFILT_READ, EV_ADD, 0, 0);
	CHECK("poll.kqueue_waits", poll(&pfd, 1, 100) == 0, "revents %#x",
	    pfd.revents);
	if ((pid = fork()) == 0) {
		usleep(100000);
		write(pp[1], "x", 1);
		_exit(0);
	}
	clock_gettime(CLOCK_MONOTONIC, &a);
	int n = poll(&pfd, 1, 5000);
	clock_gettime(CLOCK_MONOTONIC, &b);
	long ms = (b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000;
	CHECK("poll.kqueue_wakes", n == 1 && ms >= 90 && ms < 1000,
	    "%d after %ld ms", n, ms);
	waitpid(pid, NULL, 0);
	close(kq); close(pp[0]); close(pp[1]);
}

int
main(void)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	t_pipe();
	t_socket();
	t_timer();
	t_exact();
	t_signal();
	t_fork();
	t_poll();
	t_proc();
	t_vnode();
	t_user();
	t_fifo();
	t_pty();
	t_devnull_and_close();
	printf("kqtest: %d passed, %d failed\n", npass, nfail);
	return nfail != 0;
}
