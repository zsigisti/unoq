/*
 * btctl: talk to btd.  MIT license, see LICENSE.
 */
#include <sys/socket.h>
#include <sys/un.h>
#include <err.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static const char usage[] =
"usage: btctl [-c socket] command\n"
"  status               our address and the paired devices\n"
"  scan [seconds]       list devices in range\n"
"  pair address|name    pair with a device (put it in pairing mode first)\n"
"  accept               let a phone or computer pair, for a terminal here\n"
"  play                 sound from standard input: 44.1 kHz, stereo, 16 bit\n"
"  connect|disconnect address|name   stay connected to a speaker, or not\n"
"  forget address|name  remove a pairing\n"
"  input                print key, button and movement events\n"
"  events               print connections as they come and go\n";

int
main(int argc, char **argv)
{
	struct sockaddr_un sun = { .sun_family = AF_UNIX };
	const char *path = "/var/run/btd.sock";
	char buf[4096], cmd[256] = "";
	size_t n = 0;
	int s, c;

	while ((c = getopt(argc, argv, "+c:")) != -1) {
		if (c != 'c') {
			fputs(usage, stderr);
			return 2;
		}
		path = optarg;
	}
	if (optind == argc) {
		fputs(usage, stderr);
		return 2;
	}
	for (int i = optind; i < argc; i++)
		if (snprintf(cmd + strlen(cmd), sizeof(cmd) - strlen(cmd),
		    "%s%s", argv[i], i + 1 < argc ? " " : "\n") >=
		    (int)(sizeof(cmd) - strlen(cmd)) && !strchr(cmd, '\n'))
			errx(2, "command too long");
	snprintf(sun.sun_path, sizeof(sun.sun_path), "%s", path);
	if ((s = socket(AF_UNIX, SOCK_STREAM, 0)) < 0)
		err(1, "socket");
	if (connect(s, (struct sockaddr *)&sun, sizeof(sun)) < 0)
		err(1, "%s (is btd running?)", path);
	if (write(s, cmd, strlen(cmd)) < 0)
		err(1, "write");
	setvbuf(stdout, NULL, _IOLBF, 0);
	int sound = !strcmp(cmd, "play\n"), go = !sound;
	struct pollfd p[2] = { { s, POLLIN, 0 }, { 0, POLLIN, 0 } };
	signal(SIGPIPE, SIG_IGN);	/* btd says why it stopped */
	for (;;) {
		if (poll(p, go ? 2 : 1, -1) < 0)
			err(1, "poll");
		if (go && p[1].revents) {
			static char in[16384];
			ssize_t r = read(0, in, sound ? sizeof(in) : 128);

			if (r <= 0) {
				p[1].fd = -1;	/* e.g. </dev/null */
				if (sound)
					shutdown(s, SHUT_WR);
			} else if (sound) {
				for (ssize_t w, at = 0; at < r; at += w)
					if ((w = write(s, in + at,
					    (size_t)(r - at))) < 0) {
						p[1].fd = -1;
						break;
					}
			}
			else if (write(s, in, (size_t)r) < 0)
				err(1, "write");
		}
		if (p[0].revents) {
			ssize_t r = read(s, buf + n, sizeof(buf) - 1 - n);
			char *nl;

			if (r <= 0)
				errx(1, "btd went away");
			n += (size_t)r;
			buf[n] = 0;
			while ((nl = memchr(buf, '\n', n)) != NULL) {
				*nl = 0;
				if (!strcmp(buf, "."))
					return 0;
				if (buf[0] == '!')
					errx(1, "%s", buf + 1);
				if (sound && !strcmp(buf, ">"))
					go = 1;
				else
					puts(buf[0] == '?' ? buf + 1 : buf);
				n -= (size_t)(nl + 1 - buf);
				memmove(buf, nl + 1, n);
			}
			if (n == sizeof(buf) - 1)
				n = 0;
		}
	}
}
