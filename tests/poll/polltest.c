/*
 * polltest: poll(2) and select(2) wake because of the event itself.  The
 * kernel also looks again every 100 ms, which would hide a lost wakeup as a
 * slow one: every event here must arrive well under that, many times over.
 */
#include <sys/types.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <netinet/in.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <util.h>

#define ROUNDS	40
#define SLOW	50.0		/* ms */

static int fails;

static double
now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

struct job { int fd; int rd; size_t n; volatile double at; };

static void *
later(void *a)
{
	struct job *j = a;
	static char buf[65536];
	size_t n = j->n;

	usleep(3000 + arc4random_uniform(4000));
	j->at = now();
	if (j->rd)
		while (n > 0) {
			ssize_t r = read(j->fd, buf, n < sizeof(buf) ? n : sizeof(buf));
			if (r <= 0)
				break;
			n -= r;
		}
	else if (n == 0)
		close(j->fd);
	else
		write(j->fd, "x\n", 2);
	return NULL;
}

/* wait for ev on wfd while another thread does j */
static double
wait1(int wfd, short ev, struct job *j, int sel)
{
	pthread_t t;
	double at;
	int r;

	pthread_create(&t, NULL, later, j);
	if (sel) {
		fd_set s;
		struct timeval tv = { 5, 0 };
		FD_ZERO(&s);
		FD_SET(wfd, &s);
		r = select(wfd + 1, ev & POLLIN ? &s : NULL,
		    ev & POLLOUT ? &s : NULL, NULL, &tv);
	} else {
		struct pollfd p = { wfd, ev, 0 };
		r = poll(&p, 1, 5000);
	}
	at = now();
	pthread_join(t, NULL);
	return r == 1 ? at - j->at : 1e9;
}

static void
result(const char *what, double worst, int slow)
{
	/* a loaded host may stop the VM for a moment: one slow one passes */
	int bad = slow > 1;
	printf("%s %s: worst %.1f ms, %d of %d slow\n", bad ? "FAIL" : "PASS",
	    what, worst, slow, ROUNDS);
	fails += bad;
}

/* in: what is written to w shows up at r; out: w is full until r is read */
static void
pairtest(const char *what, int r, int w, int full)
{
	char name[64], b[65536];
	double worst = 0;
	int slow = 0;

	for (int i = 0; i < ROUNDS; i++) {
		struct job j = { w, 0, 2, 0 };
		double d = wait1(r, POLLIN, &j, i & 1);
		if (d > worst) worst = d;
		slow += d > SLOW;
		read(r, b, sizeof(b));
	}
	snprintf(name, sizeof(name), "%s in", what);
	result(name, worst, slow);
	if (!full)
		return;
	memset(b, 'y', sizeof(b));
	worst = slow = 0;
	for (int i = 0; i < ROUNDS; i++) {
		size_t n = 0;
		ssize_t k;
		int still = 0;
		fcntl(w, F_SETFL, O_NONBLOCK);
		/* TCP moves data on for a moment: full is full for 5 ms */
		while (still < 3) {
			if ((k = write(w, b, 4096)) > 0) {
				n += k;
				still = 0;
			} else {
				still++;
				usleep(2000);
			}
		}
		struct job j = { r, 1, n, 0 };
		double d = wait1(w, POLLOUT, &j, i & 1);
		if (d > worst) worst = d;
		slow += d > SLOW;
		fcntl(w, F_SETFL, 0);
	}
	snprintf(name, sizeof(name), "%s out", what);
	result(name, worst, slow);
}

static void
closetest(const char *what, int (*mk)(int *))
{
	double worst = 0;
	int slow = 0, fd[2];

	for (int i = 0; i < ROUNDS; i++) {
		if (mk(fd) != 0) { perror(what); fails++; return; }
		struct job j = { fd[1], 0, 0, 0 };
		double d = wait1(fd[0], POLLIN, &j, i & 1);
		if (d > worst) worst = d;
		slow += d > SLOW;
		close(fd[0]);
		if (slow > 1)
			break;		/* up to 5 s each: that will do */
	}
	result(what, worst, slow);
}

static int mkpipe(int *f) { return pipe(f); }
static int mkunix(int *f) { return socketpair(AF_UNIX, SOCK_STREAM, 0, f); }
static int mkdgram(int *f) { return socketpair(AF_UNIX, SOCK_DGRAM, 0, f); }

static int
mktcp(int *f)
{
	struct sockaddr_in a = { .sin_family = AF_INET };
	socklen_t l = sizeof(a);
	int s = socket(AF_INET, SOCK_STREAM, 0);

	a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (bind(s, (void *)&a, sizeof(a)) || listen(s, 1) ||
	    getsockname(s, (void *)&a, &l))
		return -1;
	f[1] = socket(AF_INET, SOCK_STREAM, 0);
	if (connect(f[1], (void *)&a, sizeof(a)))
		return -1;
	f[0] = accept(s, NULL, NULL);
	close(s);
	return f[0] < 0;
}

/* many pollers on one pipe, all woken by one event */
static void *
one(void *a)
{
	struct pollfd p = { *(int *)a, POLLIN, 0 };
	double *t = malloc(sizeof(*t));
	*t = poll(&p, 1, 5000) == 1 ? now() : 1e9;
	return t;
}

static void
crowd(void)
{
	double worst = 0;
	int slow = 0;

	for (int i = 0; i < ROUNDS; i++) {
		pthread_t t[8];
		int f[2];
		pipe(f);
		for (int k = 0; k < 8; k++)
			pthread_create(&t[k], NULL, one, &f[0]);
		usleep(8000);
		double at = now();
		write(f[1], "x", 1);
		for (int k = 0; k < 8; k++) {
			double *d;
			pthread_join(t[k], (void **)&d);
			if (*d - at > worst) worst = *d - at;
			slow += *d - at > SLOW;
			free(d);
		}
		close(f[0]);
		close(f[1]);
	}
	result("8 pollers, one event", worst, slow);
}

/* a recv() that is waiting when the other end closes: ECONNRESET, at once */
static void
dgramrecv(void)
{
	struct timeval tv = { 2, 0 };
	double worst = 0;
	int slow = 0, fd[2];
	char c;

	for (int i = 0; i < ROUNDS; i++) {
		pthread_t t;

		mkdgram(fd);
		setsockopt(fd[0], SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
		struct job j = { fd[1], 0, 0, 0 };
		pthread_create(&t, NULL, later, &j);
		ssize_t r = recv(fd[0], &c, 1, 0);
		double d = now();
		pthread_join(t, NULL);
		d = r == -1 && errno == ECONNRESET ? d - j.at : 1e9;
		if (d > worst) worst = d;
		slow += d > SLOW;
		close(fd[0]);
		if (slow > 1)
			break;
	}
	result("unix datagram closed, recv", worst, slow);
}

int
main(void)
{
	struct termios t;
	int f[2];

	mkpipe(f); pairtest("pipe", f[0], f[1], 1);
	mkunix(f); pairtest("unix socket", f[0], f[1], 1);
	mkdgram(f); pairtest("unix datagram", f[0], f[1], 0);
	if (mktcp(f) == 0)
		pairtest("tcp", f[0], f[1], 1);
	else
		fails++, printf("FAIL tcp over loopback\n");
	unlink("/tmp/pt.fifo");
	mkfifo("/tmp/pt.fifo", 0600);
	f[0] = open("/tmp/pt.fifo", O_RDWR);
	pairtest("fifo", f[0], f[0], 0);
	unlink("/tmp/pt.fifo");
	if (openpty(&f[0], &f[1], NULL, NULL, NULL) == 0) {
		tcgetattr(f[1], &t);
		cfmakeraw(&t);
		tcsetattr(f[1], TCSANOW, &t);
		pairtest("pty master", f[0], f[1], 0);
		pairtest("pty slave", f[1], f[0], 0);
	}
	closetest("pipe closed", mkpipe);
	closetest("unix socket closed", mkunix);
	closetest("unix datagram closed", mkdgram);
	dgramrecv();
	closetest("tcp closed", mktcp);
	crowd();

	/* timeouts end when they should */
	double worst = 0, early = 0;
	for (int i = 0; i < 50; i++) {
		int ms = 1 + i % 20;
		double a = now();
		poll(NULL, 0, ms);
		double d = now() - a - ms;
		if (d > worst) worst = d;
		if (d < early) early = d;
	}
	printf("%s timeouts: %.2f ms early, %.2f ms late at worst\n",
	    early < -0.01 || worst > SLOW ? "FAIL" : "PASS", -early, worst);
	fails += early < -0.01 || worst > SLOW;
	printf("polltest: %d failed\n", fails);
	return fails != 0;
}
