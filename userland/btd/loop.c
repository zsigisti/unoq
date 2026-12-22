/* btd: the event loop.  MIT license, see LICENSE. */
#include <err.h>
#include <errno.h>
#include <poll.h>
#include <string.h>
#include "btd.h"

#define NTIMER	64
#define NFD	32

static struct { timer_fn fn; void *arg; int64_t at; } timers[NTIMER];
static struct pollfd pfds[NFD];
static struct { fd_fn fn; void *arg; } fds[NFD];
static int nfds;

void
timer_del(timer_fn fn, void *arg)
{
	for (int i = 0; i < NTIMER; i++)
		if (timers[i].fn == fn && timers[i].arg == arg)
			timers[i].fn = NULL;
}

void
timer_set(timer_fn fn, void *arg, int ms)
{
	timer_del(fn, arg);
	for (int i = 0; i < NTIMER; i++)
		if (timers[i].fn == NULL) {
			timers[i].fn = fn;
			timers[i].arg = arg;
			timers[i].at = now_ms() + ms;
			return;
		}
	btd_restart("out of timers");
}

int
fd_add(int fd, int ev, fd_fn fn, void *arg)
{
	if (nfds == NFD) {
		errno = EMFILE;
		return -1;
	}
	pfds[nfds].fd = fd;
	pfds[nfds].events = (short)ev;
	pfds[nfds].revents = 0;
	fds[nfds].fn = fn;
	fds[nfds].arg = arg;
	nfds++;
	return 0;
}

void
fd_events(int fd, int ev)
{
	for (int i = 0; i < nfds; i++)
		if (pfds[i].fd == fd)
			pfds[i].events = (short)ev;
}

/* the entry goes away in loop_run(), which may be walking the table */
void
fd_del(int fd)
{
	for (int i = 0; i < nfds; i++)
		if (pfds[i].fd == fd) {
			pfds[i].fd = -1;
			pfds[i].revents = 0;
			fds[i].fn = NULL;
		}
}

void
loop_run(void)
{
	for (;;) {
		int64_t now = now_ms(), left = 60000;
		int n = 0;

		for (int i = 0; i < NTIMER; i++) {
			timer_fn fn = timers[i].fn;

			if (fn != NULL && timers[i].at <= now) {
				timers[i].fn = NULL;
				fn(timers[i].arg);
			}
		}
		for (int i = 0; i < NTIMER; i++)
			if (timers[i].fn != NULL && timers[i].at - now < left)
				left = timers[i].at - now;
		for (int i = 0; i < nfds; i++)
			if (fds[i].fn != NULL) {
				pfds[n] = pfds[i];
				fds[n++] = fds[i];
			}
		nfds = n;
		if (poll(pfds, (nfds_t)nfds, left < 0 ? 0 : (int)left) < 0) {
			if (errno == EINTR)
				continue;
			err(1, "poll");
		}
		n = nfds;		/* new ones wait for the next round */
		for (int i = 0; i < n; i++)
			if (fds[i].fn != NULL && pfds[i].revents)
				fds[i].fn(pfds[i].fd, pfds[i].revents,
				    fds[i].arg);
	}
}
