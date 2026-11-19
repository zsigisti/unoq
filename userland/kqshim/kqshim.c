/*
 * kqshim: kqueue(2)/kevent(2) emulated with poll(2) and fstat(2), for
 * OpenBSD programs that call kevent() directly (resolvd).  The unoq
 * kernel has no kqueue yet; programs that go through libevent already
 * fall back to poll on their own.  Link it ahead of libc (-lkqshim).
 *
 * Supported: EVFILT_READ and EVFILT_WRITE on any descriptor poll(2)
 * understands (data = FIONREAD for reads), and EVFILT_VNODE with
 * NOTE_DELETE, NOTE_WRITE, NOTE_EXTEND, NOTE_TRUNCATE and NOTE_ATTRIB,
 * found by comparing fstat(2) results once a second.  NOTE_RENAME can't
 * be seen this way and is never reported.  EV_ADD, EV_DELETE,
 * EV_ENABLE, EV_DISABLE, EV_ONESHOT, EV_CLEAR (implied for VNODE).
 * Everything else fails with EINVAL in the change's EV_ERROR slot or
 * as the call's error.
 */
#include <sys/types.h>
#include <sys/event.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define KQ_MAX		8	/* kqueues per process */
#define KN_MAX		64	/* registered events per kqueue */
#define VNODE_MS	1000	/* how often EVFILT_VNODE files are checked */

struct knote_s {
	struct kevent	kev;		/* as registered */
	struct stat	st;		/* EVFILT_VNODE: last seen */
	int		used, disabled;
};

struct kq_s {
	int		fd;		/* placeholder descriptor, -1 = free */
	struct knote_s	kn[KN_MAX];
};

static struct kq_s kqs[KQ_MAX] = {
	[0 ... KQ_MAX - 1] = { .fd = -1 }
};

static struct kq_s *
kq_lookup(int fd)
{
	int i;
	struct stat st;

	for (i = 0; i < KQ_MAX; i++)
		if (kqs[i].fd == fd && fd != -1) {
			/* closed and reused for something else? */
			if (fstat(fd, &st) == -1) {
				kqs[i].fd = -1;
				return NULL;
			}
			return &kqs[i];
		}
	return NULL;
}

int
kqueue(void)
{
	int i, fd;

	for (i = 0; i < KQ_MAX; i++)
		if (kqs[i].fd == -1 || fcntl(kqs[i].fd, F_GETFD) == -1)
			break;
	if (i == KQ_MAX) {
		errno = EMFILE;
		return -1;
	}
	/* a real descriptor, so close(2) and fd numbering behave */
	if ((fd = open("/dev/null", O_RDONLY | O_CLOEXEC)) == -1)
		return -1;
	memset(&kqs[i], 0, sizeof(kqs[i]));
	kqs[i].fd = fd;
	return fd;
}

int
kqueue1(int flags)
{
	return kqueue();
}

static struct knote_s *
kn_find(struct kq_s *kq, const struct kevent *ev)
{
	int i;

	for (i = 0; i < KN_MAX; i++)
		if (kq->kn[i].used && kq->kn[i].kev.ident == ev->ident &&
		    kq->kn[i].kev.filter == ev->filter)
			return &kq->kn[i];
	return NULL;
}

static int
kn_change(struct kq_s *kq, const struct kevent *ev)
{
	struct knote_s *kn = kn_find(kq, ev);
	int i;

	if (ev->filter != EVFILT_READ && ev->filter != EVFILT_WRITE &&
	    ev->filter != EVFILT_VNODE)
		return EINVAL;
	if (ev->flags & EV_DELETE) {
		if (kn == NULL)
			return ENOENT;
		kn->used = 0;
		return 0;
	}
	if (ev->flags & EV_ADD) {
		if (fcntl((int)ev->ident, F_GETFD) == -1)
			return EBADF;
		if (kn == NULL) {
			for (i = 0; i < KN_MAX; i++)
				if (!kq->kn[i].used)
					break;
			if (i == KN_MAX)
				return ENOMEM;
			kn = &kq->kn[i];
			memset(kn, 0, sizeof(*kn));
			kn->used = 1;
		}
		kn->kev = *ev;
		if (ev->filter == EVFILT_VNODE &&
		    fstat((int)ev->ident, &kn->st) == -1)
			return errno;
	}
	if (kn == NULL)
		return ENOENT;
	if (ev->flags & EV_DISABLE)
		kn->disabled = 1;
	if (ev->flags & (EV_ENABLE | EV_ADD))
		kn->disabled = (ev->flags & EV_DISABLE) != 0;
	return 0;
}

/* what changed on a watched file since the last look */
static u_int
vnode_check(struct knote_s *kn)
{
	struct stat st;
	u_int ff = 0;

	if (fstat((int)kn->kev.ident, &st) == -1 || st.st_nlink == 0)
		ff |= NOTE_DELETE;
	else {
		if (st.st_size < kn->st.st_size)
			ff |= NOTE_TRUNCATE;
		if (st.st_size > kn->st.st_size)
			ff |= NOTE_EXTEND;
		if (timespeccmp(&st.st_mtim, &kn->st.st_mtim, !=) ||
		    st.st_size != kn->st.st_size)
			ff |= NOTE_WRITE;
		if (timespeccmp(&st.st_ctim, &kn->st.st_ctim, !=) &&
		    !(ff & NOTE_WRITE))
			ff |= NOTE_ATTRIB;
		kn->st = st;
	}
	return ff & kn->kev.fflags;
}

static int
ms_left(const struct timespec *end)
{
	struct timespec now, d;

	clock_gettime(CLOCK_MONOTONIC, &now);
	if (timespeccmp(&now, end, >=))
		return 0;
	timespecsub(end, &now, &d);
	return d.tv_sec * 1000 + (d.tv_nsec + 999999) / 1000000;
}

int
kevent(int kqfd, const struct kevent *changes, int nchanges,
    struct kevent *events, int nevents, const struct timespec *timeout)
{
	struct kq_s *kq = kq_lookup(kqfd);
	struct pollfd pfd[KN_MAX];
	struct knote_s *pkn[KN_MAX];
	struct timespec end;
	int i, n, np, err, out = 0, hasvnode, wait;

	if (kq == NULL) {
		errno = EBADF;
		return -1;
	}
	for (i = 0; i < nchanges; i++) {
		err = kn_change(kq, &changes[i]);
		if (err == 0 && !(changes[i].flags & EV_RECEIPT))
			continue;
		if (out < nevents) {
			events[out] = changes[i];
			events[out].flags = EV_ERROR;
			events[out].data = err;
			out++;
		} else if (err) {
			errno = err;
			return -1;
		}
	}
	if (out > 0 || nevents == 0)
		return out;

	if (timeout) {
		clock_gettime(CLOCK_MONOTONIC, &end);
		timespecadd(&end, timeout, &end);
	}
	for (;;) {
		np = hasvnode = 0;
		for (i = 0; i < KN_MAX; i++) {
			struct knote_s *kn = &kq->kn[i];

			if (!kn->used || kn->disabled)
				continue;
			if (kn->kev.filter == EVFILT_VNODE) {
				hasvnode = 1;
				continue;
			}
			pfd[np].fd = (int)kn->kev.ident;
			pfd[np].events = kn->kev.filter == EVFILT_READ ?
			    POLLIN : POLLOUT;
			pfd[np].revents = 0;
			pkn[np++] = kn;
		}
		wait = timeout ? ms_left(&end) : -1;
		if (hasvnode && (wait < 0 || wait > VNODE_MS))
			wait = VNODE_MS;
		n = poll(pfd, np, wait);
		if (n == -1)
			return -1;	/* EINTR included, as kevent does */
		for (i = 0; i < np && out < nevents; i++) {
			struct knote_s *kn = pkn[i];
			int avail = 0;

			if (pfd[i].revents == 0)
				continue;
			events[out] = kn->kev;
			events[out].flags = kn->kev.flags & ~(EV_ADD |
			    EV_ENABLE | EV_DISABLE | EV_CLEAR | EV_ONESHOT);
			events[out].fflags = 0;
			events[out].data = 0;
			if (pfd[i].revents & POLLNVAL) {
				events[out].flags |= EV_ERROR;
				events[out].data = EBADF;
			} else if (kn->kev.filter == EVFILT_READ &&
			    ioctl(pfd[i].fd, FIONREAD, &avail) == 0)
				events[out].data = avail;
			if (pfd[i].revents & POLLHUP)
				events[out].flags |= EV_EOF;
			if (kn->kev.flags & EV_ONESHOT)
				kn->used = 0;
			out++;
		}
		for (i = 0; i < KN_MAX && out < nevents; i++) {
			struct knote_s *kn = &kq->kn[i];
			u_int ff;

			if (!kn->used || kn->disabled ||
			    kn->kev.filter != EVFILT_VNODE)
				continue;
			if ((ff = vnode_check(kn)) == 0)
				continue;
			events[out] = kn->kev;
			events[out].flags = 0;
			events[out].fflags = ff;
			events[out].data = 0;
			if (kn->kev.flags & EV_ONESHOT)
				kn->used = 0;
			out++;
		}
		if (out > 0)
			return out;
		if (timeout && ms_left(&end) == 0)
			return 0;
	}
}
