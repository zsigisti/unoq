/*
 * modemd: brings up the modem processor, on which the Wi-Fi firmware runs,
 * and serves it.  MIT license, see LICENSE.
 *
 * Feeds the firmware to /dev/mpss, then speaks QRTR over /dev/qrtr: packets
 * between numbered ports of numbered nodes (we are 1, the modem is 0).
 * Services announce themselves with a number; the messages to them are QMI.
 *
 * When the modem crashes, or at SIGHUP, it starts all over: that takes some
 * ten seconds, and wcn0 keeps its settings meanwhile.
 */
#include <sys/ioctl.h>
#include <sys/mpssio.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "modemd.h"

enum { T_DATA = 1, T_HELLO, T_BYE, T_NEW_SERVER, T_DEL_SERVER, T_DEL_CLIENT,
	T_RESUME_TX, T_EXIT, T_PING, T_NEW_LOOKUP, T_DEL_LOOKUP };

const char *fwdir = "/etc/firmware/wlan", *statedir = "/var/db/modem";
int verbose;
static int qfd = -1;
static int64_t t0;
static char **args;
static volatile sig_atomic_t hup;
static int hello;		/* the modem has said it */

#define MAXTRIES	5	/* in a row; then wifiwatch(8) reboots */
#define HELLO_TIMEOUT	15000	/* ms to its first message, sent at once */
#define WLAN_TIMEOUT	60000	/* ms from the start to a working Wi-Fi */

static const struct { uint32_t service, instance, port; } ours[] = {
	{ 14, 1, PORT_RMTFS },		/* version 1 */
	{ 4096, 1, PORT_TFTP },
	{ 64, 0x101, PORT_SERVREG },
};

int64_t
now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

void
mlog(const char *fmt, ...)
{
	int64_t t = now_ms() - t0;
	va_list ap;

	fprintf(stderr, "modemd %lld.%03lld: ", (long long)t / 1000,
	    (long long)t % 1000);
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
}

static void
put32(uint8_t *p, uint32_t v)
{
	for (int i = 0; i < 4; i++, v >>= 8)
		p[i] = (uint8_t)v;
}

static void
send_type(uint32_t type, uint32_t sport, struct from to, const void *p,
    size_t n)
{
	static uint8_t b[32 + 16352];
	size_t total = 32 + ((n + 3) & ~(size_t)3);

	if (total > sizeof(b))
		return;
	memset(b + total - 4, 0, 4);
	put32(b, 1);
	put32(b + 4, type);
	put32(b + 8, NODE_US);
	put32(b + 12, sport);
	put32(b + 16, 0);
	put32(b + 20, (uint32_t)n);
	put32(b + 24, to.node);
	put32(b + 28, to.port);
	memcpy(b + 32, p, n);
	if (write(qfd, b, total) != (ssize_t)total)
		mlog("sending to %u:%u: %s", to.node, to.port,
		    strerror(errno));
}

void
qrtr_send(uint32_t sport, struct from to, const void *p, size_t n)
{
	send_type(T_DATA, sport, to, p, n);
}

static void
control(uint32_t node, uint32_t type, uint32_t a, uint32_t b, uint32_t c,
    uint32_t d)
{
	uint8_t p[20];
	struct from to = { node, PORT_CTRL };

	put32(p, type);
	put32(p + 4, a);
	put32(p + 8, b);
	put32(p + 12, c);
	put32(p + 16, d);
	send_type(type, PORT_CTRL, to, p, 20);
}

static void
announce(uint32_t node)
{
	for (size_t i = 0; i < sizeof(ours) / sizeof(ours[0]); i++)
		control(node, T_NEW_SERVER, ours[i].service, ours[i].instance,
		    NODE_US, ours[i].port);
}

static void
input(const uint8_t *b, size_t n)
{
	uint32_t type, dport, confirm, size, dnode;
	struct from who;
	const uint8_t *p;

	if (n >= 32 && get(b, 4) == 1) {
		type = get(b + 4, 4);
		who.node = get(b + 8, 4);
		who.port = get(b + 12, 4);
		confirm = get(b + 16, 4);
		size = get(b + 20, 4);
		dnode = get(b + 24, 4);
		dport = get(b + 28, 4);
		p = b + 32;
	} else if (n >= 16 && b[0] == 3) {	/* the short header */
		type = b[1];
		confirm = b[2] & 1;
		size = get(b + 4, 4);
		who.node = get(b + 8, 2);
		who.port = get(b + 10, 2);
		dnode = get(b + 12, 2);
		dport = get(b + 14, 2);
		if (who.port == 0xfffe)
			who.port = PORT_CTRL;
		if (dport == 0xfffe)
			dport = PORT_CTRL;
		p = b + 16 + (size_t)b[3] * 4;
		if (p > b + n)
			return;
	} else {
		mlog("a packet of %zu bytes makes no sense", n);
		return;
	}
	if (size > (size_t)(b + n - p))
		return;
	if (verbose > 1)
		mlog("from %u:%u to %u:%u, type %u, %u bytes", who.node,
		    who.port, dnode, dport, type, size);
	if (type != T_DATA) {
		if (size < 4)
			return;
		if (type == T_HELLO) {
			mlog("the modem says hello (node %u)", who.node);
			hello = 1;
			control(who.node, T_HELLO, 0, 0, 0, 0);
			announce(who.node);
		} else if (type == T_NEW_SERVER && size >= 20) {
			struct from s = { get(p + 12, 4), get(p + 16, 4) };

			if (verbose)
				mlog("service %u, version %u, at %u:%u",
				    get(p + 4, 4), get(p + 8, 4), s.node,
				    s.port);
			if (get(p + 4, 4) == 69)
				wlfw_server(s);
		} else if (type == T_DEL_SERVER && size >= 20) {
			if (get(p + 4, 4) == 69)
				mlog("the Wi-Fi firmware is gone");
		} else if (type == T_BYE)
			mlog("the modem says goodbye");
		return;
	}
	if (confirm) {			/* it counts what we have taken */
		uint8_t r[20] = { T_RESUME_TX };

		put32(r + 4, NODE_US);
		put32(r + 8, dport);
		send_type(T_RESUME_TX, dport, who, r, 20);
	}
	if (dport >= PORT_SESSION && dport != PORT_CTRL)
		session_input(dport, who, p, size);
	else if (dport == PORT_TFTP)
		tftp_input(who, p, size);
	else if (size < 7 || get(p + 5, 2) > size - 7)
		return;
	else if (dport == PORT_RMTFS)
		rmtfs_input(who, p, size);
	else if (dport == PORT_SERVREG)
		servreg_input(who, p, size);
	else if (dport == PORT_WLFW)
		wlfw_input(p, size);
}

static void
onhup(int sig)
{
	(void)sig;
	hup = 1;
}

/* as a new program, so that nothing of the last run is left */
static void
start_over(const char *why)
{
	const char *s = getenv("MODEMD_TRIES");
	int n = s != NULL && now_ms() - t0 < 600000 ? atoi(s) : 0;
	char b[16];

	mlog("%s", why);
	if (n >= MAXTRIES)
		errx(1, "%d times in a row, giving up", n);
	snprintf(b, sizeof(b), "%d", n + 1);
	setenv("MODEMD_TRIES", b, 1);
	sleep(1 + 5 * (unsigned)n);
	closefrom(3);
	execvp(args[0], args);
	err(1, "%s", args[0]);
}

/*
 * Stop the modem.  The kernel waits for it, and it may want to write its
 * files before, so go on serving it; reading from it fails in the end.
 */
static void
stop_modem(const char *why)
{
	static int64_t since;
	int m;

	if (since != 0) {
		if (now_ms() - since > 20000)
			errx(1, "the modem doesn't stop");
		return;
	}
	since = now_ms();
	mlog("%s: stopping the modem", why);
	if (fork() == 0) {
		if ((m = open("/dev/mpss", O_RDONLY)) < 0 ||
		    ioctl(m, MPSSIOCSTOP) < 0)
			warn("/dev/mpss");
		_exit(0);
	}
}

void
pump(int ms)
{
	static uint8_t b[16384];
	struct pollfd pfd = { .fd = qfd, .events = POLLIN };
	ssize_t n;

	if (poll(&pfd, 1, ms) <= 0)
		return;
	if ((n = read(qfd, b, sizeof(b))) > 0)
		input(b, (size_t)n);
	else if (n < 0 && errno == EIO)
		start_over("the modem is gone");
}

/* start the modem */
static void
boot(void)
{
	static uint8_t b[65536];
	char p[256], state[32] = "";
	int m, f;
	ssize_t n;

	if ((m = open("/dev/mpss", O_RDONLY)) < 0)
		err(1, "/dev/mpss");
	read(m, state, sizeof(state) - 1);
	if (strncmp(state, "running", 7) == 0) {
		/*
		 * Its modemd is gone.  It says hello only once and asks us
		 * for nothing without that, so it has to start again, unless
		 * there is a modemd after all.
		 */
		if ((f = open("/dev/qrtr", O_RDWR)) < 0)
			err(1, "/dev/qrtr");
		close(f);
		if (ioctl(m, MPSSIOCSTOP) < 0)
			err(1, "/dev/mpss");
	}
	close(m);
	state[strcspn(state, "\n")] = 0;
	if (strcmp(state, "stopped") != 0)
		mlog("the modem was %s", state);
	snprintf(p, sizeof(p), "%s/modem.mbn", fwdir);
	if ((f = open(p, O_RDONLY)) < 0)
		err(1, "%s", p);
	/* this stops one that has crashed */
	if ((m = open("/dev/mpss", O_WRONLY)) < 0)
		err(1, "/dev/mpss");
	while ((n = read(f, b, sizeof(b))) > 0)
		if (write(m, b, (size_t)n) != n)
			err(1, "/dev/mpss");
	close(f);
	if (close(m) < 0) {
		warn("starting the modem");
		start_over("it didn't start");
	}
}

int
main(int argc, char **argv)
{
	int c, up = 0;

	args = argv;
	while ((c = getopt(argc, argv, "f:s:v")) != -1)
		switch (c) {
		case 'f': fwdir = optarg; break;
		case 's': statedir = optarg; break;
		case 'v': verbose++; break;
		default:
			fprintf(stderr, "usage: modemd [-v] [-f fwdir] "
			    "[-s statedir]\n");
			return 1;
		}
	signal(SIGPIPE, SIG_IGN);
	signal(SIGCHLD, SIG_IGN);
	signal(SIGHUP, onhup);
	setvbuf(stderr, NULL, _IOLBF, 0);
	t0 = now_ms();
	/* before the modem starts: its memory must be there when it asks */
	if (services_init() < 0)
		err(1, "%s, /dev/rmtfs", statedir);
	boot();
#ifdef TEST_LATE
	sleep(TEST_LATE);
#endif
	if ((qfd = open("/dev/qrtr", O_RDWR)) < 0)
		err(1, "/dev/qrtr");
	mlog("the modem runs");
	control(0xffffffff, T_HELLO, 0, 0, 0, 0);
	for (;;) {
		pump(1000);
		if (hup)
			stop_modem("SIGHUP");
		else if (!hello && now_ms() - t0 > HELLO_TIMEOUT)
			stop_modem("the modem says nothing");
		else if ((c = wlan_run()) < 0)
			stop_modem("the Wi-Fi firmware doesn't start");
		else if (c > 0)
			up = 1;
		else if (!up && now_ms() - t0 > WLAN_TIMEOUT)
			stop_modem("no Wi-Fi firmware after a minute");
	}
}
