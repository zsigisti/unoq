/*
 * devkqtest: kqueue on character devices without a d_kqfilter of their
 * own (ttys, ptys).  Their knotes hang on one klist that a 10 ms timeout
 * re-evaluates through d_poll (spec_vnops.c, spec_poll_lock), so check
 * readiness, latency and EOF on a pty, then race knote attach/detach
 * from several processes against that timeout.
 */
#include <sys/types.h>
#include <sys/event.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>
#include <util.h>

static int npass, nfail;

#define CHECK(name, cond, ...) do {					\
	if (cond) {							\
		npass++;						\
		printf("PASS %s\n", name);				\
	} else {							\
		nfail++;						\
		printf("FAIL %s: ", name);				\
		printf(__VA_ARGS__);					\
		printf("\n");						\
	}								\
} while (0)

static double
now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

/* one event for fd/filter within ms, or 0 */
static int
wait_ev(int kq, int ms, struct kevent *out)
{
	struct timespec to = { ms / 1000, (ms % 1000) * 1000000L };

	return kevent(kq, NULL, 0, out, 1, &to);
}

static void
raw(int fd)
{
	struct termios t;

	tcgetattr(fd, &t);
	cfmakeraw(&t);
	tcsetattr(fd, TCSANOW, &t);
}

static void
basic(void)
{
	int m, s, kq, n;
	struct kevent kev, ev;
	char buf[16];
	double t0;

	if (openpty(&m, &s, NULL, NULL, NULL) != 0) {
		CHECK("openpty", 0, "errno %d", errno);
		return;
	}
	raw(s);
	kq = kqueue();
	EV_SET(&kev, s, EVFILT_READ, EV_ADD, 0, 0, NULL);
	CHECK("register read on pty slave", kevent(kq, &kev, 1, NULL, 0,
	    NULL) == 0, "errno %d", errno);
	n = wait_ev(kq, 50, &ev);
	CHECK("no read event while empty", n == 0, "n=%d", n);

	t0 = now();
	write(m, "x", 1);
	n = wait_ev(kq, 2000, &ev);
	double lat = (now() - t0) * 1000;
	CHECK("read event after master writes", n == 1 && ev.ident ==
	    (uintptr_t)s && ev.filter == EVFILT_READ, "n=%d", n);
	CHECK("read event within 100 ms", n == 1 && lat < 100,
	    "%.1f ms", lat);
	read(s, buf, sizeof(buf));
	n = wait_ev(kq, 50, &ev);
	CHECK("no read event once drained", n == 0, "n=%d", n);

	EV_SET(&kev, s, EVFILT_WRITE, EV_ADD, 0, 0, NULL);
	kevent(kq, &kev, 1, NULL, 0, NULL);
	n = wait_ev(kq, 1000, &ev);
	CHECK("write event on an idle slave", n == 1 &&
	    ev.filter == EVFILT_WRITE, "n=%d", n);
	EV_SET(&kev, s, EVFILT_WRITE, EV_DELETE, 0, 0, NULL);
	CHECK("delete write knote", kevent(kq, &kev, 1, NULL, 0, NULL) == 0,
	    "errno %d", errno);

	/* master side: the slave writes */
	EV_SET(&kev, m, EVFILT_READ, EV_ADD, 0, 0, NULL);
	kevent(kq, &kev, 1, NULL, 0, NULL);
	write(s, "y", 1);
	n = wait_ev(kq, 2000, &ev);
	CHECK("read event on the master", n == 1 && ev.ident ==
	    (uintptr_t)m, "n=%d", n);
	read(m, buf, sizeof(buf));

	/* hangup: closing the master ends the slave */
	EV_SET(&kev, m, EVFILT_READ, EV_DELETE, 0, 0, NULL);
	kevent(kq, &kev, 1, NULL, 0, NULL);
	close(m);
	n = wait_ev(kq, 2000, &ev);
	CHECK("EOF on the slave after the master closes", n == 1 &&
	    (ev.flags & EV_EOF), "n=%d flags %#x", n, n == 1 ? ev.flags : 0);
	close(s);
	close(kq);
}

/*
 * NPROC processes, each ROUNDS times: open a pty, add read and write
 * knotes, push a byte through, wait for it, then close everything, so
 * knotes are inserted and removed while the poll timeout walks the list.
 */
#define NPROC	4
#define ROUNDS	300

static int
churn(void)
{
	for (int r = 0; r < ROUNDS; r++) {
		int m, s, kq, n;
		struct kevent kev[2], ev;
		char c;

		if (openpty(&m, &s, NULL, NULL, NULL) != 0)
			return 1;
		raw(s);
		kq = kqueue();
		EV_SET(&kev[0], s, EVFILT_READ, EV_ADD, 0, 0, NULL);
		EV_SET(&kev[1], m, EVFILT_WRITE, EV_ADD | EV_ONESHOT, 0, 0,
		    NULL);
		if (kevent(kq, kev, 2, NULL, 0, NULL) != 0)
			return 2;
		write(m, "z", 1);
		for (int got = 0; got < 2; got++) {
			n = wait_ev(kq, 3000, &ev);
			if (n != 1)
				return 3;
			if (ev.filter == EVFILT_READ && read(s, &c, 1) != 1)
				return 4;
		}
		if (r % 3 == 0) {	/* leave knotes for close to remove */
			close(kq);
			close(m);
			close(s);
		} else {
			close(m);
			close(s);
			close(kq);
		}
	}
	return 0;
}

int
main(void)
{
	pid_t pids[NPROC];
	int bad = 0;
	double t0;

	basic();

	t0 = now();
	for (int i = 0; i < NPROC; i++)
		if ((pids[i] = fork()) == 0)
			_exit(churn());
	for (int i = 0; i < NPROC; i++) {
		int st;

		waitpid(pids[i], &st, 0);
		if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
			printf("child %d: status %#x\n", i, st);
			bad++;
		}
	}
	CHECK("parallel pty knote churn", bad == 0, "%d children failed",
	    bad);
	printf("churn: %d x %d rounds in %.1f s\n", NPROC, ROUNDS,
	    now() - t0);

	printf("devkqtest: %d passed, %d failed\n", npass, nfail);
	return nfail != 0;
}
