/*
 * AF_UNIX checks: socketpair(2) stream and datagram, SCM_RIGHTS
 * descriptor passing (a pipe end and a socket), poll(2) wakeups, a
 * bound/connected path socket, and unp_gc (a socket passed to itself
 * and closed).  Prints PASS/FAIL lines and exits non-zero on failure.
 */
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int failed;

static void
check(int ok, const char *what)
{
	printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
	if (!ok)
		failed = 1;
}

static int
sendfd(int s, int fd)
{
	struct msghdr msg;
	struct iovec iov;
	union {
		struct cmsghdr hdr;
		unsigned char buf[CMSG_SPACE(sizeof(int))];
	} cmsgbuf;
	struct cmsghdr *cmsg;
	char c = 'F';

	memset(&msg, 0, sizeof(msg));
	memset(&cmsgbuf, 0, sizeof(cmsgbuf));
	iov.iov_base = &c;
	iov.iov_len = 1;
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	msg.msg_control = &cmsgbuf.buf;
	msg.msg_controllen = sizeof(cmsgbuf.buf);
	cmsg = CMSG_FIRSTHDR(&msg);
	cmsg->cmsg_len = CMSG_LEN(sizeof(int));
	cmsg->cmsg_level = SOL_SOCKET;
	cmsg->cmsg_type = SCM_RIGHTS;
	*(int *)CMSG_DATA(cmsg) = fd;
	return sendmsg(s, &msg, 0) == 1 ? 0 : -1;
}

static int
recvfd(int s)
{
	struct msghdr msg;
	struct iovec iov;
	union {
		struct cmsghdr hdr;
		unsigned char buf[CMSG_SPACE(sizeof(int))];
	} cmsgbuf;
	struct cmsghdr *cmsg;
	char c;

	memset(&msg, 0, sizeof(msg));
	iov.iov_base = &c;
	iov.iov_len = 1;
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	msg.msg_control = &cmsgbuf.buf;
	msg.msg_controllen = sizeof(cmsgbuf.buf);
	if (recvmsg(s, &msg, 0) != 1 || c != 'F')
		return -1;
	cmsg = CMSG_FIRSTHDR(&msg);
	if (cmsg == NULL || cmsg->cmsg_type != SCM_RIGHTS)
		return -1;
	return *(int *)CMSG_DATA(cmsg);
}

int
main(void)
{
	int sv[2], dv[2], pfd[2], s, fd, st;
	char buf[64];
	struct pollfd p;
	pid_t pid;

	/* stream socketpair, both directions */
	check(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0, "socketpair stream");
	check(write(sv[0], "hello", 5) == 5 && read(sv[1], buf, 64) == 5 &&
	    memcmp(buf, "hello", 5) == 0, "stream 0->1");
	check(write(sv[1], "world", 5) == 5 && read(sv[0], buf, 64) == 5 &&
	    memcmp(buf, "world", 5) == 0, "stream 1->0");

	/* datagram pair keeps message boundaries */
	check(socketpair(AF_UNIX, SOCK_DGRAM, 0, dv) == 0, "socketpair dgram");
	send(dv[0], "ab", 2, 0);
	send(dv[0], "cde", 3, 0);
	check(recv(dv[1], buf, 64, 0) == 2 && recv(dv[1], buf, 64, 0) == 3,
	    "dgram boundaries");

	/* poll wakes on data written by another process */
	pid = fork();
	if (pid == 0) {
		usleep(200000);
		write(sv[1], "x", 1);
		_exit(0);
	}
	p.fd = sv[0];
	p.events = POLLIN;
	check(poll(&p, 1, 5000) == 1 && (p.revents & POLLIN), "poll wakeup");
	read(sv[0], buf, 1);
	waitpid(pid, &st, 0);

	/* SCM_RIGHTS: pass a pipe's write end to a child, which writes */
	pipe(pfd);
	pid = fork();
	if (pid == 0) {
		close(sv[0]);
		close(pfd[1]);
		fd = recvfd(sv[1]);
		if (fd < 0)
			_exit(2);
		_exit(write(fd, "via-fd", 6) == 6 ? 0 : 3);
	}
	check(sendfd(sv[0], pfd[1]) == 0, "sendmsg SCM_RIGHTS");
	close(pfd[1]);
	waitpid(pid, &st, 0);
	check(WIFEXITED(st) && WEXITSTATUS(st) == 0, "child got the fd");
	memset(buf, 0, sizeof(buf));
	check(read(pfd[0], buf, 64) == 6 && strcmp(buf, "via-fd") == 0,
	    "data through passed fd");
	check(read(pfd[0], buf, 64) == 0, "EOF once all write ends closed");

	/* pass a socket, use it in this process */
	fd = -1;
	if (sendfd(sv[0], dv[0]) == 0)
		fd = recvfd(sv[1]);
	check(fd >= 0 && fd != dv[0], "pass a socket to ourselves");
	check(fd >= 0 && send(fd, "zz", 2, 0) == 2 && recv(dv[1], buf, 64, 0)
	    == 2, "passed socket works");

	/* unp_gc: a socket in flight to itself, then closed */
	{
		int gv[2];
		socketpair(AF_UNIX, SOCK_STREAM, 0, gv);
		check(sendfd(gv[0], gv[1]) == 0, "socket in flight to itself");
		close(gv[0]);
		close(gv[1]);
	}

	/* a path socket: bind, listen, connect, accept */
	{
		struct sockaddr_un sun;
		int ls, cs, as;

		unlink("/tmp/fdpass.sock");
		memset(&sun, 0, sizeof(sun));
		sun.sun_family = AF_UNIX;
		strlcpy(sun.sun_path, "/tmp/fdpass.sock", sizeof(sun.sun_path));
		ls = socket(AF_UNIX, SOCK_STREAM, 0);
		check(bind(ls, (struct sockaddr *)&sun, sizeof(sun)) == 0,
		    "bind path socket");
		check(listen(ls, 5) == 0, "listen");
		cs = socket(AF_UNIX, SOCK_STREAM, 0);
		check(connect(cs, (struct sockaddr *)&sun, sizeof(sun)) == 0,
		    "connect path socket");
		as = accept(ls, NULL, NULL);
		check(as >= 0 && write(cs, "ping", 4) == 4 &&
		    read(as, buf, 64) == 4, "accept and talk");
		close(as);
		close(cs);
		close(ls);
		s = socket(AF_UNIX, SOCK_STREAM, 0);
		check(connect(s, (struct sockaddr *)&sun, sizeof(sun)) == -1 &&
		    errno == ECONNREFUSED, "ECONNREFUSED after close");
		close(s);
		unlink("/tmp/fdpass.sock");
	}
	printf("fdpass: %s\n", failed ? "FAILED" : "all passed");
	return failed;
}
