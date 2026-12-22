/*
 * btd: HCI packets over the UART (H4 framing), plus the chip's one-byte
 * sleep messages.  MIT license, see LICENSE.
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>
#include "btd.h"

/* the chip's in-band sleep messages; we leave that mode off, but answer */
#define IBS_SLEEP	0xfe
#define IBS_WAKE	0xfd
#define IBS_WAKE_ACK	0xfc

int h4_fd = -1;
unsigned long h4_garbage;		/* bytes that started no packet */

static uint8_t rbuf[4096];
static size_t rhead, rtail;

int
h4_open(const char *dev)
{
	struct termios t;

	if ((h4_fd = open(dev, O_RDWR | O_NONBLOCK | O_NOCTTY | O_CLOEXEC)) < 0 ||
	    tcgetattr(h4_fd, &t) < 0)
		return -1;
	cfmakeraw(&t);
	t.c_cflag |= CLOCAL | CREAD | CS8;
	return tcsetattr(h4_fd, TCSANOW, &t);
}

int
h4_speed(int baud, int flow)
{
	struct termios t;

	if (tcgetattr(h4_fd, &t) < 0)
		return -1;
	cfsetspeed(&t, (speed_t)baud);
	if (flow)
		t.c_cflag |= CRTSCTS;
	else
		t.c_cflag &= ~(tcflag_t)CRTSCTS;
	return tcsetattr(h4_fd, TCSANOW, &t);
}

void
h4_flush(void)
{
	tcflush(h4_fd, TCIFLUSH);
	rhead = rtail = 0;
}

int
h4_raw(const void *buf, size_t n)
{
	const uint8_t *p = buf;

	while (n > 0) {
		ssize_t w = write(h4_fd, p, n);

		if (w < 0 && errno == EAGAIN) {
			struct pollfd pfd = { h4_fd, POLLOUT, 0 };

			if (poll(&pfd, 1, 2000) == 0) {
				blog("the chip stopped taking data");
				errno = ETIMEDOUT;
				return -1;
			}
			continue;
		}
		if (w < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		p += w;
		n -= (size_t)w;
	}
	return 0;
}

int
h4_send(uint8_t type, const void *pkt, size_t n)
{
	uint8_t b[1 + 4 + 1024];

	if (n > sizeof(b) - 1) {
		errno = EMSGSIZE;
		return -1;
	}
	b[0] = type;
	memcpy(b + 1, pkt, n);
	bdump("<", b, n + 1);
	return h4_raw(b, n + 1);
}

/* at least one more byte into rbuf by the deadline: 1, 0 timeout, -1 error */
static int
fill(int64_t deadline)
{
	if (rhead > 0) {
		memmove(rbuf, rbuf + rhead, rtail - rhead);
		rtail -= rhead;
		rhead = 0;
	}
	for (;;) {
		struct pollfd pfd = { h4_fd, POLLIN, 0 };
		ssize_t r = read(h4_fd, rbuf + rtail, sizeof(rbuf) - rtail);
		int64_t left;

		if (r > 0) {
			rtail += (size_t)r;
			return 1;
		}
		if (r < 0 && errno != EAGAIN && errno != EINTR)
			return -1;
		if ((left = deadline - now_ms()) <= 0)
			return 0;
		if (poll(&pfd, 1, (int)left) < 0 && errno != EINTR)
			return -1;
	}
}

int
h4_recv(uint8_t *buf, size_t size, size_t *lenp, int ms)
{
	int64_t deadline = now_ms() + ms;

	for (;;) {
		uint8_t *p = rbuf + rhead;
		size_t have = rtail - rhead, hdr, need;
		int r;

		if (have > 0) {
			switch (p[0]) {
			case H4_EVT: hdr = 2; break;
			case H4_ACL: hdr = 4; break;
			case H4_SCO: hdr = 3; break;
			case IBS_WAKE:
				rhead++;
				h4_raw(&(uint8_t){ IBS_WAKE_ACK }, 1);
				continue;
			case IBS_SLEEP:
			case IBS_WAKE_ACK:
				rhead++;
				continue;
			default:
				h4_garbage++;
				bdump("garbage", p, 1);
				rhead++;
				continue;
			}
			need = 1 + hdr;
			if (have >= need) {
				need += p[0] == H4_ACL ? get16(p + 3) :
				    p[hdr];
				if (need - 1 > size || need > sizeof(rbuf)) {
					/* no such packet: we lost the framing */
					h4_garbage++;
					rhead++;
					continue;
				}
				if (have >= need) {
					bdump(">", p, need);
					memcpy(buf, p + 1, need - 1);
					*lenp = need - 1;
					rhead += need;
					return p[0];
				}
			}
		}
		if ((r = fill(deadline)) <= 0)
			return r;
	}
}
