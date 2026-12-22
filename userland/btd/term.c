/*
 * btd: a terminal over the air.  A verified device that switches the
 * terminal's notifications on gets root's shell on a pty, as on the USB
 * console (there are no passwords here); ending the connection hangs it up.  Output waits in the pty while the radio is busy, so a slow
 * link slows the program down instead of losing data.  A packet waits a
 * moment for more: the air takes one per 15 ms or so, however short.
 * MIT license, see LICENSE.
 */
#include <sys/ioctl.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>
#include <util.h>
#include "btd.h"

struct term {
	int	 fd;
	pid_t	 pid;
	int64_t	 started;
	uint8_t	 in[8192];		/* typed, not yet taken by the pty */
	size_t	 nin;
	int	 waiting;		/* GATHER ms for more output */
};
#define GATHER	6

static void term_fd(int, int, void *);
static void output(void *);

static int
events(struct conn *c)
{
	return (c->queued == 0 && !c->term->waiting ? POLLIN : 0) | (c->term->nin ? POLLOUT : 0);
}

static int
start(struct conn *c)
{
	struct winsize ws = { .ws_row = 24, .ws_col = 80 };
	struct term *t = c->term;

	t->started = now_ms();
	if ((t->pid = forkpty(&t->fd, NULL, NULL, &ws)) < 0) {
		blog("terminal: %s", strerror(errno));
		t->fd = -1;
		return -1;
	}
	if (t->pid == 0) {
		signal(SIGCHLD, SIG_DFL);
		signal(SIGPIPE, SIG_DFL);
		closefrom(3);
		unsetenv("BTD_CHILD");
		setenv("TERM", "xterm-256color", 1);
		setenv("HOME", "/root", 1);
		setenv("USER", "root", 1);
		setenv("LOGNAME", "root", 1);
		setenv("SHELL", "/bin/ksh", 1);
		setenv("PATH", "/bin:/sbin:/usr/bin:/usr/sbin:/usr/local/bin",
		    1);
		if (chdir("/root") < 0)
			(void)chdir("/");
		execl("/bin/ksh", "-ksh", (char *)NULL);
		_exit(1);
	}
	fcntl(t->fd, F_SETFD, FD_CLOEXEC);
	fcntl(t->fd, F_SETFL, O_NONBLOCK);
	if (fd_add(t->fd, POLLIN, term_fd, c) < 0) {
		kill(t->pid, SIGHUP);
		close(t->fd);
		t->fd = -1;
		return -1;
	}
	return 0;
}

int
term_open(struct conn *c)
{
	if ((c->term = calloc(1, sizeof(*c->term))) == NULL)
		return -1;
	if (start(c) < 0) {
		free(c->term);
		c->term = NULL;
		return -1;
	}
	ctl_event("terminal opened by %s", conn_name(c));
	return 0;
}

static void
again(void *arg)
{
	struct conn *c = arg;

	if (c->term && c->term->fd < 0 && start(c) < 0)
		timer_set(again, c, 5000);
}

static void
hangup(struct term *t)
{
	if (t->fd < 0)
		return;
	fd_del(t->fd);
	close(t->fd);			/* sends the login SIGHUP */
	t->fd = -1;
	t->nin = 0;
}

void
term_close(struct conn *c)
{
	if (c->term == NULL)
		return;
	timer_del(again, c);
	timer_del(output, c);
	hangup(c->term);
	explicit_bzero(c->term, sizeof(*c->term));
	free(c->term);
	c->term = NULL;
	ctl_event("terminal closed by %s", conn_name(c));
}

static void
feed(struct conn *c)
{
	struct term *t = c->term;

	while (t->nin > 0) {
		ssize_t w = write(t->fd, t->in, t->nin);

		if (w <= 0)
			break;		/* full; an error shows up in read */
		t->nin -= (size_t)w;
		memmove(t->in, t->in + w, t->nin);
	}
	fd_events(t->fd, events(c));
}

void
term_input(struct conn *c, const uint8_t *p, size_t n)
{
	struct term *t = c->term;

	if (t == NULL || t->fd < 0)
		return;
	if (n > sizeof(t->in) - t->nin) {
		blog("terminal: input too fast, %zu bytes lost",
		    n - (sizeof(t->in) - t->nin));
		n = sizeof(t->in) - t->nin;
	}
	memcpy(t->in + t->nin, p, n);
	t->nin += n;
	feed(c);
}

static void
output(void *arg)
{
	struct conn *c = arg;
	struct term *t = c->term;
	uint8_t b[LE_MTU] = { 0x1b };
	ssize_t r;

	t->waiting = 0;
	if (t->fd < 0)
		return;
	put16(b + 1, H_TERM_OUT);
	/* a few packets ahead keep the radio busy */
	while (c->queued < 4) {
		r = read(t->fd, b + 3, c->mtu - 3);
		if (r < 0 && (errno == EAGAIN || errno == EINTR))
			break;
		if (r <= 0) {			/* logged out: a new shell */
			hangup(t);
			timer_set(again, c,
			    now_ms() - t->started < 2000 ? 3000 : 100);
			return;
		}
		l2cap_send(c, CID_ATT, b, 3 + (size_t)r);
	}
	fd_events(t->fd, events(c));
}

static void
term_fd(int fd, int rev, void *arg)
{
	struct conn *c = arg;

	if (rev & POLLOUT)
		feed(c);
	if ((rev & ~POLLOUT) && !c->term->waiting) {
		c->term->waiting = 1;
		timer_set(output, c, GATHER);
		fd_events(fd, events(c));
	}
}

void
term_room(struct conn *c)
{
	if (c->term->fd >= 0)
		fd_events(c->term->fd, events(c));
}
