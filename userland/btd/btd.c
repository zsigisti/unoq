/*
 * btd: the Bluetooth daemon.
 *
 *   btd [-dsv] [-t tty] [-f firmware dir] [-c socket] [-b state dir]
 *
 * -d stays in the foreground, -s keeps the UART at 115200 baud, -v tells
 * more, -vv shows every packet.  MIT license, see LICENSE.
 */
#include <sys/file.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "br.h"

static char **args;

/* one btd at a time; the lock lasts as long as the process */
static void
lock(void)
{
	char path[256];

	snprintf(path, sizeof(path), "%s/lock", store_dir);
	int fd = open(path, O_RDWR | O_CREAT, 0600);

	if (fd < 0)
		err(1, "%s", path);
	if (flock(fd, LOCK_EX | LOCK_NB) < 0)
		errx(1, "already running");
}

/* starting failed: a few more tries, the chip may be in an odd state */
static int
again(void)
{
	const char *s = getenv("BTD_TRY");
	char n[8];
	int try = s ? atoi(s) : 0;

	if (try >= 4) {
		blog("giving up");
		return 1;
	}
	snprintf(n, sizeof(n), "%d", try + 1);
	setenv("BTD_TRY", n, 1);
	btd_restart("start-up failed");
}

/* the chip or we lost track: begin again; what matters is on disk */
void
btd_restart(const char *why)
{
	blog("%s; starting over", why);
	sleep(2);
	closefrom(3);
	execvp(args[0], args);
	err(1, "%s", args[0]);
}

static void
uart_fd(int fd, int rev, void *arg)
{
	(void)fd, (void)arg;
	if (rev & (POLLERR | POLLHUP | POLLNVAL))
		btd_restart("the UART is gone");
	hci_input();
}

int
main(int argc, char **argv)
{
	const char *dev = "/dev/ttyQ2", *fw = "/etc/firmware/qca",
	    *sock = "/var/run/btd.sock";
	int c, fast = 1, fg = 0;
	int64_t t = now_ms();

	args = argv;
	while ((c = getopt(argc, argv, "b:c:df:st:v")) != -1)
		switch (c) {
		case 'b': store_dir = optarg; break;
		case 'c': sock = optarg; break;
		case 'd': fg = 1; break;
		case 'f': fw = optarg; break;
		case 's': fast = 0; break;
		case 't': dev = optarg; break;
		case 'v': verbose++; break;
		default:
			fprintf(stderr, "usage: btd [-dsv] [-t tty] [-f fwdir] "
			    "[-c socket] [-b statedir]\n");
			return 1;
		}
	signal(SIGPIPE, SIG_IGN);
	signal(SIGCHLD, SIG_IGN);	/* terminals' logins: no zombies */
	setvbuf(stderr, NULL, _IOLBF, 0);
	if (store_load() < 0)
		return 1;
	lock();
	if (h4_open(dev) < 0)
		err(1, "%s", dev);
	if (qca_start(fw, fast) < 0 || hci_init() < 0)
		return again();
	br_init();
	snd_init();
	unsetenv("BTD_TRY");
	if (ctl_init(sock) < 0)
		err(1, "%s", sock);
	blog("ready in %lld ms, address %s", (long long)(now_ms() - t),
	    addr_str(&hci_addr));
	if (!fg && getenv("BTD_CHILD") == NULL) {
		setenv("BTD_CHILD", "1", 1);
		if (daemon(0, 1) < 0)
			err(1, "daemon");
	}
	if (fd_add(h4_fd, POLLIN, uart_fd, NULL) < 0)
		return 1;
	hci_input();
	le_update();
	br_update();
	loop_run();
}
