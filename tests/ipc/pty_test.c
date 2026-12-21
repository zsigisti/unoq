/*
 * Pseudo-terminal tests: openpty(3) through /dev/ptm, a shell driven
 * through the master, job control keys, SIGWINCH, hangup on master
 * close, packet mode, flow control.
 */
#include <sys/types.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <signal.h>
#include <termios.h>
#include <util.h>
#include "tutil.h"

static char buf[16384];

static void
writes(int fd, const char *s)
{
	write(fd, s, strlen(s));
}
static int repfd = -1;

static void
report(int sig)
{
	const char *m = sig == SIGINT ? "INT\n" : sig == SIGTSTP ? "TSTP\n" :
	    sig == SIGWINCH ? "WINCH\n" : sig == SIGHUP ? "HUP\n" : "?\n";
	write(repfd, m, strlen(m));
}

static void
test_shell(void)
{
	char name[16];
	int m, s, st;
	pid_t pid;

	CHECK("openpty", openpty(&m, &s, name, NULL, NULL) == 0);
	printf("  pty: %s\n", name);
	CHECK("ttyname(slave)", ttyname(s) && strcmp(ttyname(s), name) == 0);
	CHECK("isatty(slave)", isatty(s));
	if ((pid = fork()) == 0) {
		close(m);
		login_tty(s);
		execl("/bin/sh", "sh", (char *)NULL);
		_exit(127);
	}
	close(s);
	writes(m, "test -t 0 && echo hel''lo-$((6*7))\n");
	CHECK("shell output via master", expect(m, "hello-42", 5000, buf,
	    sizeof(buf)));
	writes(m, "exit 3\n");
	waitpid(pid, &st, 0);
	CHECK("shell exit status", WIFEXITED(st) && WEXITSTATUS(st) == 3);
	while (read(m, buf, sizeof(buf)) > 0)	/* drain the echo */
		;
	CHECK("master reads EOF once the slave is closed",
	    read(m, buf, sizeof(buf)) == 0);
	close(m);
}

static void
test_signals(void)
{
	struct winsize ws = { 40, 100, 0, 0 }, ws2;
	int m, s, p[2], st;
	pid_t pid;

	openpty(&m, &s, NULL, NULL, NULL);
	pipe(p);
	if ((pid = fork()) == 0) {
		struct sigaction sa;

		close(m);
		close(p[0]);
		repfd = p[1];
		memset(&sa, 0, sizeof(sa));
		sa.sa_handler = report;
		sigaction(SIGINT, &sa, NULL);
		sigaction(SIGTSTP, &sa, NULL);
		sigaction(SIGWINCH, &sa, NULL);
		sigaction(SIGHUP, &sa, NULL);
		setsid();
		if (ioctl(s, TIOCSCTTY, 0) == -1)
			write(repfd, "NOCTTY\n", 7);
		if (tcgetpgrp(s) == getpgrp())
			write(repfd, "FG\n", 3);
		write(repfd, "READY\n", 6);
		for (;;)
			pause();
	}
	close(p[1]);
	CHECK("child took the slave as ctty", expect(p[0], "READY", 5000, buf,
	    sizeof(buf)) && strstr(buf, "FG") && !strstr(buf, "NOCTTY"));
	writes(m, "\003");
	CHECK("^C -> SIGINT to foreground group", expect(p[0], "INT", 3000,
	    buf, sizeof(buf)));
	writes(m, "\032");
	CHECK("^Z -> SIGTSTP to foreground group", expect(p[0], "TSTP", 3000,
	    buf, sizeof(buf)));
	ioctl(m, TIOCSWINSZ, &ws);
	CHECK("TIOCSWINSZ on master -> SIGWINCH", expect(p[0], "WINCH", 3000,
	    buf, sizeof(buf)));
	CHECK("TIOCGWINSZ on slave sees it", ioctl(s, TIOCGWINSZ, &ws2) == 0 &&
	    ws2.ws_row == 40 && ws2.ws_col == 100);
	writes(m, "\034");	/* ^\ = SIGQUIT, not caught: kills it */
	pid_t r = 0;
	for (long t = now_ms(); r == 0 && now_ms() - t < 3000; usleep(10000))
		r = waitpid(pid, &st, WNOHANG);
	CHECK("^\\ killed the child (SIGQUIT)", r == pid &&
	    WIFSIGNALED(st) && WTERMSIG(st) == SIGQUIT);
	close(m);
	close(s);
	close(p[0]);
}

static void
test_hangup(void)
{
	int m, s, p[2], st;
	pid_t pid;
	char c;

	openpty(&m, &s, NULL, NULL, NULL);
	pipe(p);
	if ((pid = fork()) == 0) {
		struct sigaction sa;

		close(m);
		close(p[0]);
		repfd = p[1];
		memset(&sa, 0, sizeof(sa));
		sa.sa_handler = report;
		sigaction(SIGHUP, &sa, NULL);
		/* blocked until sigsuspend: a HUP before it would be lost */
		sigset_t hup, old;
		sigemptyset(&hup);
		sigaddset(&hup, SIGHUP);
		sigprocmask(SIG_BLOCK, &hup, &old);
		setsid();
		ioctl(s, TIOCSCTTY, 0);
		write(repfd, "READY\n", 6);
		sigsuspend(&old);
		/* the terminal is dead now */
		ssize_t n = read(s, &c, 1);
		write(repfd, n == 0 ? "EOF\n" : "NOEOF\n", n == 0 ? 4 : 6);
		n = write(s, "x", 1);
		write(repfd, n == -1 && errno == EIO ? "EIO\n" : "NOEIO\n",
		    n == -1 && errno == EIO ? 4 : 6);
		write(repfd, "END\n", 4);
		_exit(0);
	}
	close(p[1]);
	close(s);
	expect(p[0], "READY", 5000, buf, sizeof(buf));
	close(m);
	expect(p[0], "END", 15000, buf, sizeof(buf));	/* slow when loaded */
	CHECK("master close -> SIGHUP", strstr(buf, "HUP") != NULL);
	CHECK("slave read after hangup -> EOF", strstr(buf, "EOF\n") &&
	    !strstr(buf, "NOEOF"));
	CHECK("slave write after hangup -> EIO", strstr(buf, "EIO") &&
	    !strstr(buf, "NOEIO"));
	waitpid(pid, &st, 0);
	close(p[0]);
}

static void
test_revoke(void)
{
	int m, s, st;
	pid_t pid;

	openpty(&m, &s, NULL, NULL, NULL);
	if ((pid = fork()) == 0) {
		close(m);
		setsid();
		ioctl(s, TIOCSCTTY, 0);
		_exit(0);		/* session leader leaves */
	}
	waitpid(pid, &st, 0);
	/* our own slave descriptor was revoked with the session */
	CHECK("leader exit revokes the slave: write -> EIO",
	    write(s, "x", 1) == -1 && errno == EIO);
	CHECK("  read -> EOF", read(s, buf, 1) == 0);
	fcntl(m, F_SETFL, O_NONBLOCK);
	CHECK("  master sees EOF", read(m, buf, sizeof(buf)) == 0);
	close(s);
	close(m);
}

static void
test_ksh_jobs(void)
{
	int m, s, st;
	pid_t pid;
	long t0;

	openpty(&m, &s, NULL, NULL, NULL);
	if ((pid = fork()) == 0) {
		close(m);
		login_tty(s);
		setenv("PS1", "ksh$ ", 1);
		setenv("ENV", "/dev/null", 1);
		execl("/bin/ksh", "ksh", "-i", (char *)NULL);
		_exit(127);
	}
	close(s);
	expect(m, "ksh$ ", 5000, buf, sizeof(buf));
	t0 = now_ms();
	writes(m, "sleep 30\n");
	usleep(500000);
	writes(m, "\003");
	writes(m, "echo after-$((1+1))\n");
	CHECK("ksh: ^C interrupts a foreground job",
	    expect(m, "after-2", 8000, buf, sizeof(buf)) &&
	    now_ms() - t0 < 10000);
	writes(m, "sleep 31\n");
	usleep(500000);
	writes(m, "\032");
	CHECK("ksh: ^Z suspends a foreground job",
	    expect(m, "Suspended", 5000, buf, sizeof(buf)));
	writes(m, "jobs -l; echo jobs-$((2+2))\n");
	CHECK("ksh: jobs lists it", expect(m, "jobs-4", 5000, buf,
	    sizeof(buf)) && strstr(buf, "sleep 31"));
	writes(m, "kill -9 %1; wait; exit 0\n");
	/*
	 * If ksh has not reaped the killed job yet, the first exit only
	 * says "You have stopped jobs"; a second one always exits.
	 */
	pid_t r = 0;
	for (long t = now_ms(); r == 0 && now_ms() - t < 3000; usleep(10000))
		r = waitpid(pid, &st, WNOHANG);
	if (r == 0) {
		writes(m, "exit 0\n");
		waitpid(pid, &st, 0);
	}
	CHECK("ksh exits cleanly", WIFEXITED(st) && WEXITSTATUS(st) == 0);
	close(m);
}

static void
test_packet(void)
{
	struct termios t;
	int m, s, on = 1;
	unsigned char b[64];
	ssize_t n;

	openpty(&m, &s, NULL, NULL, NULL);
	fcntl(m, F_SETFL, O_NONBLOCK);
	n = read(m, b, sizeof(b));
	CHECK("master read, nothing queued -> EAGAIN", n == -1 &&
	    errno == EAGAIN);
	CHECK("TIOCPKT", ioctl(m, TIOCPKT, &on) == 0);
	tcflush(s, TCIFLUSH);
	n = read(m, b, sizeof(b));
	CHECK("packet: flush reported", n == 1 &&
	    (b[0] & TIOCPKT_FLUSHREAD));
	write(s, "xy", 2);
	n = read(m, b, sizeof(b));
	CHECK("packet: data has a 0 header", n == 3 && b[0] == 0 &&
	    memcmp(b + 1, "xy", 2) == 0);
	tcgetattr(s, &t);
	cfmakeraw(&t);
	tcsetattr(s, TCSANOW, &t);
	n = read(m, b, sizeof(b));
	CHECK("packet: raw mode -> NOSTOP", n == 1 &&
	    (b[0] & TIOCPKT_NOSTOP));
	close(s);
	close(m);
}

static void
test_bulk(void)
{
	struct termios t;
	int m, s, st;
	pid_t pid;
	size_t total = 0, want = 200000;
	unsigned sum = 0, wantsum = 0;

	openpty(&m, &s, NULL, NULL, NULL);
	tcgetattr(s, &t);
	cfmakeraw(&t);
	tcsetattr(s, TCSANOW, &t);
	for (size_t i = 0; i < want; i++)
		wantsum = wantsum * 31 + (unsigned char)('a' + i % 26);
	if ((pid = fork()) == 0) {
		char ob[1000];
		close(m);
		for (size_t i = 0; i < want; ) {
			size_t k;
			for (k = 0; k < sizeof(ob) && i < want; k++, i++)
				ob[k] = 'a' + i % 26;
			if (write(s, ob, k) != (ssize_t)k)
				_exit(1);
		}
		_exit(0);
	}
	while (total < want) {
		struct pollfd pfd = { m, POLLIN, 0 };
		if (poll(&pfd, 1, 5000) <= 0)
			break;
		ssize_t n = read(m, buf, sizeof(buf));
		if (n <= 0)
			break;
		for (ssize_t i = 0; i < n; i++)
			sum = sum * 31 + (unsigned char)buf[i];
		total += n;
	}
	waitpid(pid, &st, 0);
	CHECK("200 KB through the slave with flow control", total == want &&
	    sum == wantsum && WIFEXITED(st) && WEXITSTATUS(st) == 0);

	/* and the other way: master -> slave in raw mode */
	if ((pid = fork()) == 0) {
		size_t got = 0;
		unsigned sm = 0;
		close(m);
		while (got < want) {
			ssize_t n = read(s, buf, sizeof(buf));
			if (n <= 0)
				_exit(2);
			for (ssize_t i = 0; i < n; i++)
				sm = sm * 31 + (unsigned char)buf[i];
			got += n;
		}
		_exit(sm == wantsum ? 0 : 3);
	}
	for (size_t i = 0; i < want; ) {
		char ob[700];
		size_t k;
		for (k = 0; k < sizeof(ob) && i < want; k++, i++)
			ob[k] = 'a' + i % 26;
		if (write(m, ob, k) != (ssize_t)k)
			break;
	}
	waitpid(pid, &st, 0);
	CHECK("200 KB master -> slave", WIFEXITED(st) && WEXITSTATUS(st) == 0);
	close(s);
	close(m);
}

static void
test_many(void)
{
	int m[12], s[12], ok = 1;
	char names[12][16];

	for (int i = 0; i < 12; i++)
		if (openpty(&m[i], &s[i], names[i], NULL, NULL) == -1)
			ok = 0;
	for (int i = 0; ok && i < 12; i++)
		for (int j = 0; j < i; j++)
			if (strcmp(names[i], names[j]) == 0)
				ok = 0;
	CHECK("12 ptys at once, distinct", ok);
	for (int i = 0; i < 12; i++) {
		close(m[i]);
		close(s[i]);
	}
}

int
main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	signal(SIGPIPE, SIG_IGN);
	alarm(240);		/* a hang is a failure, not a stuck console */
	test_shell();
	test_signals();
	test_hangup();
	test_revoke();
	test_ksh_jobs();
	test_packet();
	test_bulk();
	test_many();
	return t_done("pty_test");
}
