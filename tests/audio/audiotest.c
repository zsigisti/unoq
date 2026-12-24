/*
 * audiotest: /dev/audio0 with this program as the loudspeaker (it opens
 * /dev/audiosink, so btd must not be running): mixing, volume, waiting,
 * underruns, and what happens when the speaker goes away.  Run as root.
 */
#include <sys/types.h>
#include <sys/ioctl.h>
#include <sys/audioio.h>
#include <sys/audiosink.h>
#include <sys/wait.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int pass, fail, sink;

static void
ck(int ok, const char *what)
{
	if (!ok)
		printf("FAIL %s (errno %d)\n", what, errno);
	ok ? pass++ : fail++;
}

static double
now(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

static void
ready(int on)
{
	if (ioctl(sink, AUDIOSINK_READY, &on) < 0)
		err(1, "AUDIOSINK_READY");
}

static int
out(void)
{
	return open("/dev/audio0", O_WRONLY);
}

static int
readable(int ms)
{
	struct pollfd p = { .fd = sink, .events = POLLIN };

	return poll(&p, 1, ms) == 1 && (p.revents & POLLIN);
}

static void
setvol(int level, int mute)
{
	int fd = open("/dev/audioctl0", O_RDWR);
	mixer_ctrl_t c = { .dev = 1, .type = AUDIO_MIXER_VALUE };

	c.un.value.num_channels = 1;
	c.un.value.level[0] = (u_char)level;
	ck(ioctl(fd, AUDIO_MIXER_WRITE, &c) == 0, "set the volume");
	c.dev = 2;
	c.type = AUDIO_MIXER_ENUM;
	c.un.ord = mute;
	ck(ioctl(fd, AUDIO_MIXER_WRITE, &c) == 0, "set mute");
	close(fd);
}

/* n frames of a constant */
static void
fill(int fd, int v, int n)
{
	int16_t *b = malloc((size_t)n * 4);

	for (int i = 0; i < 2 * n; i++)
		b[i] = (int16_t)v;
	if (write(fd, b, (size_t)n * 4) != n * 4)
		ck(0, "write");
	free(b);
}

/* one read of 512 bytes; the sample all of it has, or -99999 */
static int
one(void)
{
	int16_t b[256];

	if (read(sink, b, sizeof(b)) != sizeof(b))
		return -99999;
	for (int i = 1; i < 256; i++)
		if (b[i] != b[0])
			return -99999;
	return b[0];
}

static volatile int written;
static void *
writer(void *arg)
{
	int fd = *(int *)arg;
	static char b[4096];

	for (int i = 0; i < 64; i++) {		/* 256 KiB: 1.5 s of sound */
		if (write(fd, b, sizeof(b)) != sizeof(b))
			return (void *)(intptr_t)errno;
		written++;
	}
	return NULL;
}

static volatile int pumping;
static void *
pump(void *arg)
{
	char b[1764];				/* 10 ms */

	(void)arg;
	while (pumping) {
		(void)!read(sink, b, sizeof(b));
		usleep(10000);
	}
	return NULL;
}

int
main(void)
{
	struct audio_swpar ap;
	struct audio_pos ps;
	struct pollfd p;
	pthread_t t, t2;
	void *ret;
	int a, b, c, st;
	double t0;

	signal(SIGPIPE, SIG_IGN);
	alarm(50);
	if ((sink = open("/dev/audiosink", O_RDONLY)) < 0)
		err(1, "/dev/audiosink");
	ck(open("/dev/audiosink", O_RDONLY) < 0 && errno == EBUSY,
	    "only one sink");
	ck(out() < 0 && errno == ENXIO, "no speaker: ENXIO");
	ready(1);
	ck(one() == -99999 && errno == EAGAIN, "nothing to play: EAGAIN");
	ck(open("/dev/audio0", O_RDONLY) < 0 && errno == ENXIO,
	    "no recording");

	/* parameters */
	a = out();
	b = out();
	ck(a >= 0 && b >= 0, "two at once");
	AUDIO_INITPAR(&ap);
	ap.rate = 8000;
	ap.pchan = 1;
	ck(ioctl(a, AUDIO_SETPAR, &ap) == 0 && ioctl(a, AUDIO_GETPAR, &ap) ==
	    0 && ap.rate == 44100 && ap.pchan == 2 && ap.bits == 16 &&
	    ap.sig == 1 && ap.le == 1 && ap.rchan == 0, "parameters");

	/* mixing, and that each stops on its own */
	setvol(255, 0);
	ck(!readable(0), "silent at first");
	fill(a, 1000, 4096);
	ck(readable(0), "sound wakes the sink");
	fill(b, 234, 8192);
	ck(one() == 1234, "mixed");
	for (int i = 1; i < 32; i++)
		one();
	ck(one() == 234, "one left");
	ck(ioctl(a, AUDIO_GETPOS, &ps) == 0 && ps.play_pos == 16384,
	    "position");
	fill(a, 32000, 4096);
	fill(b, 32000, 4096);
	for (int i = 0; i < 31; i++)
		one();
	ck(one() == 32767, "clipped, not wrapped");
	ck(ioctl(a, AUDIO_STOP) == 0 && ioctl(b, AUDIO_STOP) == 0 &&
	    !readable(0), "stopped at once");
	ck(ioctl(a, AUDIO_START) == 0 && ioctl(b, AUDIO_START) == 0, "start");

	/* volume */
	setvol(128, 0);
	fill(a, 10000, 4096);
	c = one();
	ck(c > 2400 && c < 2650, "half the slider is a quarter");
	setvol(255, 1);
	ck(one() == 0, "muted");
	setvol(255, 0);
	ck(one() == 10000, "back at full volume");
	ioctl(a, AUDIO_STOP);
	ioctl(a, AUDIO_START);

	/* a little sound starts by itself after 50 ms */
	fill(a, 5, 256);
	ck(one() == 0, "waits for more at first");
	usleep(60000);
	ck(one() == 5, "then plays what there is");
	while (one() != -99999)
		;

	/* poll and a full buffer */
	p.fd = a;
	p.events = POLLOUT;
	ck(poll(&p, 1, 0) == 1 && (p.revents & POLLOUT), "room");
	written = 0;
	pthread_create(&t, NULL, writer, &a);
	usleep(100000);
	c = written;
	ck(c == 15, "writes until the buffer is full");
	ck(poll(&p, 1, 50) == 0, "no room");
	pumping = 1;
	t0 = now();
	pthread_create(&t2, NULL, pump, NULL);
	pthread_join(t, &ret);
	ck(ret == NULL && now() - t0 > 0.9 && now() - t0 < 2.5,
	    "then as fast as it plays");

	/* close plays the rest */
	fill(b, 7, 8820);
	t0 = now();
	close(b);
	ck(now() - t0 > 0.12 && now() - t0 < 0.6, "close waits for the rest");
	pumping = 0;
	pthread_join(t2, NULL);

	/* a killed program does not hang on a sink that sleeps */
	if ((c = fork()) == 0) {
		fill(b = out(), 1, 20000);
		_exit(0);
	}
	usleep(100000);
	t0 = now();
	kill(c, SIGTERM);
	waitpid(c, &st, 0);
	ck(WIFSIGNALED(st) && now() - t0 < 0.5, "a signal ends the wait");
	while (one() != -99999)
		;

	/* the speaker goes away while someone waits */
	pthread_create(&t, NULL, writer, &a);
	usleep(100000);
	ready(0);
	pthread_join(t, &ret);
	ck((intptr_t)ret == EIO, "speaker gone: EIO");
	ck(poll(&p, 1, 0) == 1 && (p.revents & POLLHUP), "and POLLHUP");
	ready(1);
	ck(write(a, "abcd", 4) < 0 && errno == EIO, "the old stream is over");
	b = out();
	ck(b >= 0, "a new one plays");
	close(sink);
	ck(write(b, "abcd", 4) < 0 && errno == EIO, "sink closed: EIO");
	ck(out() < 0 && errno == ENXIO, "and ENXIO again");
	close(a);
	close(b);
	printf("audiotest: %d passed, %d failed\n", pass, fail);
	return fail != 0;
}
