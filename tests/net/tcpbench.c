/*
 * TCP throughput benchmark.
 *
 *   tcpbench loop <MiB> [swap|noshut]   loopback (127.0.0.1), both
 *                                     directions; "swap" reverses the
 *                                     phase order, "noshut" skips the
 *                                     shutdown() between phases
 *   tcpbench send <host> <port> <MiB>   connect and send MiB, report MB/s
 *   tcpbench recv <port> <MiB>          listen, receive MiB, report MB/s
 *
 * The payload is a repeated pattern; both sides print a 64-bit FNV-1a
 * checksum of the bytes moved so corruption is visible.
 */
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <err.h>
#include <errno.h>
#include <netdb.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define BUFSZ (256 * 1024)

static unsigned char buf[BUFSZ];

static void
fillbuf(void)
{
	unsigned int x = 0x9e3779b9;
	size_t i;

	for (i = 0; i < sizeof(buf); i++) {
		x ^= x << 13;
		x ^= x >> 17;
		x ^= x << 5;
		buf[i] = (unsigned char)x;
	}
}

static uint64_t
fnv(const void *p, size_t n, uint64_t h)
{
	const unsigned char *c = p;

	while (n--) {
		h ^= *c++;
		h *= 1099511628211ULL;
	}
	return h;
}

static double
now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

/* send exactly len bytes of the pattern; returns checksum */
static int
sendall(int fd, size_t len, uint64_t *ckp)
{
	uint64_t h = 1469598103934665603ULL;
	size_t left = len;
	ssize_t n;

	while (left) {
		size_t chunk = left < sizeof(buf) ? left : sizeof(buf);
		n = send(fd, buf, chunk, 0);
		if (n <= 0)
			return -1;
		h = fnv(buf, n, h);
		left -= n;
	}
	*ckp = h;
	return 0;
}

/* receive exactly len bytes, verifying pattern offset implicitly via fnv */
static int
recvall(int fd, size_t len, uint64_t *ckp)
{
	uint64_t h = 1469598103934665603ULL;
	size_t left = len;
	ssize_t n;

	while (left) {
		size_t chunk = left < sizeof(buf) ? left : sizeof(buf);
		n = recv(fd, buf, chunk, 0);
		if (n <= 0)
			return -1;
		h = fnv(buf, n, h);
		left -= n;
	}
	*ckp = h;
	return 0;
}

static void
report(const char *dir, size_t len, double dt, uint64_t ck)
{
	printf("%s: %zu bytes in %.3fs = %.1f MB/s ck %016llx\n",
	    dir, len, dt, len / dt / 1e6, (unsigned long long)ck);
	fflush(stdout);
}

static int
connect_to(const char *host, const char *port)
{
	struct addrinfo hints, *res, *rp;
	int fd, e;

	memset(&hints, 0, sizeof(hints));
	hints.ai_family = AF_UNSPEC;
	hints.ai_socktype = SOCK_STREAM;
	if ((e = getaddrinfo(host, port, &hints, &res)) != 0)
		errx(1, 0, "getaddrinfo: %s", gai_strerror(e));
	for (rp = res; rp; rp = rp->ai_next) {
		fd = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
		if (fd < 0)
			continue;
		if (connect(fd, rp->ai_addr, rp->ai_addrlen) == 0) {
			freeaddrinfo(res);
			return fd;
		}
		close(fd);
	}
	freeaddrinfo(res);
	errx(1, "connect");
}

static int
listener(int *portp)
{
	int fd, one = 1;
	struct sockaddr_in sa;
	socklen_t sl = sizeof(sa);

	fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0)
		err(1, "socket");
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	sa.sin_port = 0;
	if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0)
		err(1, "bind");
	if (getsockname(fd, (struct sockaddr *)&sa, &sl) < 0)
		err(1, "getsockname");
	if (listen(fd, 4) < 0)
		err(1, "listen");
	*portp = ntohs(sa.sin_port);
	return fd;
}

int
main(int argc, char **argv)
{
	size_t len;
	long mib;
	int fd, port, status;
	pid_t pid;
	double t0;
	uint64_t ck;

	fillbuf();
	if (argc < 2)
		errx(1, "usage: tcpbench loop <MiB> | send <host> <port> <MiB> | recv <port> <MiB>");

	if (!strcmp(argv[1], "send")) {
		if (argc != 5)
			errx(1, "usage: tcpbench send <host> <port> <MiB>");
		mib = atol(argv[4]);
		len = (size_t)mib << 20;
		fd = connect_to(argv[2], argv[3]);
		t0 = now();
		if (sendall(fd, len, &ck) < 0)
			err(1, "send");
		report("send", len, now() - t0, ck);
		shutdown(fd, SHUT_WR);
		close(fd);
		return 0;
	}

	if (!strcmp(argv[1], "recv")) {
		struct sockaddr_in sa;
		socklen_t sl;
		int c;

		if (argc != 4)
			errx(1, "usage: tcpbench recv <port> <MiB>");
		mib = atol(argv[3]);
		len = (size_t)mib << 20;
		fd = socket(AF_INET, SOCK_STREAM, 0);
		if (fd < 0)
			err(1, "socket");
		{
			int one = 1;
			setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one,
			    sizeof(one));
		}
		memset(&sa, 0, sizeof(sa));
		sa.sin_family = AF_INET;
		sa.sin_addr.s_addr = htonl(INADDR_ANY);
		sa.sin_port = htons(atoi(argv[2]));
		if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0)
			err(1, "bind");
		sl = sizeof(sa);
		if (getsockname(fd, (struct sockaddr *)&sa, &sl) < 0)
			err(1, "getsockname");
		if (listen(fd, 4) < 0)
			err(1, "listen");
		printf("listening on %d\n", ntohs(sa.sin_port));
		fflush(stdout);
		c = accept(fd, NULL, NULL);
		if (c < 0)
			err(1, "accept");
		t0 = now();
		if (recvall(c, len, &ck) < 0)
			err(1, "recv");
		report("recv", len, now() - t0, ck);
		close(c);
		close(fd);
		return 0;
	}

	if (!strcmp(argv[1], "loop")) {
		char pbuf[8];
		int lfd, cfd, afd;
		struct sockaddr_in sa;
		socklen_t sl;

		if (argc != 3 && argc != 4)
			errx(1, "usage: tcpbench loop <MiB> [swap|noshut]");
		mib = atol(argv[2]);
		len = (size_t)mib << 20;

		lfd = listener(&port);
		snprintf(pbuf, sizeof(pbuf), "%d", port);

		/* Optional 4th arg: "swap" reverses the phase order,
		 * "noshut" skips the shutdown() between phases. */
		int swap = argc == 4 && !strcmp(argv[3], "swap");
		pid = fork();
		if (pid == 0) {
			int c = accept(lfd, NULL, NULL);
			if (c < 0)
				_exit(2);
			if (!swap) {
				t0 = now();
				if (recvall(c, len, &ck) == 0)
					report("loop parent->child", len, now() - t0, ck);
				t0 = now();
				if (sendall(c, len, &ck) == 0)
					report("loop child->parent", len, now() - t0, ck);
			} else {
				t0 = now();
				if (sendall(c, len, &ck) == 0)
					report("loop child->parent", len, now() - t0, ck);
				t0 = now();
				if (recvall(c, len, &ck) == 0)
					report("loop parent->child", len, now() - t0, ck);
			}
			close(c);
			_exit(0);
		}
		close(lfd);
		cfd = connect_to("127.0.0.1", pbuf);
		if (!swap) {
			t0 = now();
			if (sendall(cfd, len, &ck) < 0)
				err(1, "send");
			report("loop parent->child", len, now() - t0, ck);
			if (argc < 4 || strcmp(argv[3], "noshut"))
				shutdown(cfd, SHUT_WR);
			t0 = now();
			if (recvall(cfd, len, &ck) < 0)
				err(1, "recv");
			report("loop child->parent", len, now() - t0, ck);
		} else {
			t0 = now();
			if (recvall(cfd, len, &ck) < 0)
				err(1, "recv");
			report("loop child->parent", len, now() - t0, ck);
			t0 = now();
			if (sendall(cfd, len, &ck) < 0)
				err(1, "send");
			report("loop parent->child", len, now() - t0, ck);
			shutdown(cfd, SHUT_WR);
		}
		close(cfd);
		waitpid(pid, &status, 0);
		(void)sa; (void)sl; (void)afd;
		return 0;
	}

	errx(1, "unknown mode");
}
