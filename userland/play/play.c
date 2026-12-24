/*
 * play: sound files (WAV) or raw sound to /dev/audio0.
 * volume: how loud /dev/audio0 is.  The same program under two names.
 * MIT license, see LICENSE.
 */
#include <sys/types.h>
#include <sys/ioctl.h>
#include <sys/audioio.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define SAVED	"/var/db/volume"
#define OUT_RATE 44100

/* ---- volume ---- */

static void
mixer(int fd, int dev, int type, int *v, int set)
{
	mixer_ctrl_t c;

	memset(&c, 0, sizeof(c));
	c.dev = dev;
	c.type = type;
	if (type == AUDIO_MIXER_VALUE) {
		c.un.value.num_channels = 1;
		c.un.value.level[0] = (u_char)*v;
	} else
		c.un.ord = *v;
	if (ioctl(fd, set ? AUDIO_MIXER_WRITE : AUDIO_MIXER_READ, &c) < 0)
		err(1, "/dev/audioctl0");
	*v = type == AUDIO_MIXER_VALUE ? c.un.value.level[0] : c.un.ord;
}

static int
volume(int argc, char **argv)
{
	int fd = open("/dev/audioctl0", O_RDWR), level = 0, mute = 0, now, set;
	const char *a = argc > 1 ? argv[1] : NULL;
	char *end;
	FILE *f;

	if (fd < 0)
		err(1, "/dev/audioctl0");
	mixer(fd, 1, AUDIO_MIXER_VALUE, &level, 0);
	mixer(fd, 2, AUDIO_MIXER_ENUM, &mute, 0);
	now = (level * 100 + 127) / 255;
	if (argc > 2)
		goto usage;
	if (a != NULL && strcmp(a, "-r") == 0) {	/* rc: as it was */
		if ((f = fopen(SAVED, "r")) == NULL)
			return 0;
		if (fscanf(f, "%d %d", &now, &mute) != 2 || now < 0 ||
		    now > 100 || mute < 0 || mute > 1)
			errx(1, "%s: not understood", SAVED);
		fclose(f);
	} else if (a != NULL) {
		if (strcmp(a, "mute") == 0 || strcmp(a, "unmute") == 0)
			mute = a[0] == 'm';
		else {
			set = (int)strtol(a, &end, 10);
			if (*a == '\0' || (*end != '\0' && strcmp(end, "%")))
				goto usage;
			if (*a == '+' || *a == '-')
				set += now;
			else if (set > 100)
				goto usage;
			now = set < 0 ? 0 : set > 100 ? 100 : set;
			mute = 0;
		}
	}
	if (a != NULL) {
		level = (now * 255 + 50) / 100;
		mixer(fd, 1, AUDIO_MIXER_VALUE, &level, 1);
		mixer(fd, 2, AUDIO_MIXER_ENUM, &mute, 1);
		if (strcmp(a, "-r") == 0)
			return 0;
		/* for the next boot, if we may */
		if ((f = fopen(SAVED, "w")) != NULL) {
			fprintf(f, "%d %d\n", now, mute);
			fclose(f);
		}
	}
	printf("%d%%%s\n", now, mute ? ", muted" : "");
	return 0;
usage:
	fprintf(stderr, "usage: volume [0-100 | +N | -N | mute | unmute]\n");
	return 1;
}

/* ---- the sound in a file ---- */

struct snd {
	FILE	*f;
	const char *name;
	int	 rate, chan, bytes, isfloat;	/* bytes per sample */
	uint64_t left;				/* bytes; UINT64_MAX: to the end */
};

static uint32_t
le(const uint8_t *p, int n)
{
	uint32_t v = 0;

	while (n-- > 0)
		v = v << 8 | p[n];
	return v;
}

/* RIFF: chunks, of which "fmt " and "data" matter */
static void
wav_open(struct snd *s)
{
	uint8_t h[40];
	int have = 0;

	if (fread(h, 1, 12, s->f) != 12 || memcmp(h, "RIFF", 4) != 0 ||
	    memcmp(h + 8, "WAVE", 4) != 0)
		errx(1, "%s: not a WAV file (raw sound: play -c 2 -r 44100)",
		    s->name);
	while (fread(h, 1, 8, s->f) == 8) {
		uint32_t n = le(h + 4, 4), k;

		if (memcmp(h, "data", 4) == 0) {
			if (!have)
				break;
			/* 0 or all ones: written by a pipe that did not know */
			s->left = n == 0 || n >= 0xfffffff0 ? UINT64_MAX : n;
			return;
		}
		if (memcmp(h, "fmt ", 4) == 0 && n >= 16) {
			int tag;

			k = n > sizeof(h) ? sizeof(h) : n;
			if (fread(h, 1, k, s->f) != k)
				break;
			n -= k;
			tag = (int)le(h, 2);
			if (tag == 0xfffe && k >= 26)
				tag = (int)le(h + 24, 2);
			s->chan = (int)le(h + 2, 2);
			s->rate = (int)le(h + 4, 4);
			s->bytes = (int)le(h + 14, 2) / 8;
			s->isfloat = tag == 3;
			if ((tag != 1 && tag != 3) || s->chan < 1 ||
			    s->chan > 8 || s->rate < 1000 || s->rate > 384000 ||
			    s->bytes < 1 || s->bytes > 4 ||
			    (tag == 3 && s->bytes != 4))
				errx(1, "%s: this kind of WAV is not supported",
				    s->name);
			have = 1;
		}
		for (n += n & 1; n > 0; n--)
			if (getc(s->f) == EOF)
				break;
	}
	errx(1, "%s: damaged WAV file", s->name);
}

/* one frame as two channels, -1..1; 0 at the end */
static int
frame(struct snd *s, float *out)
{
	uint8_t b[32];
	float v[8] = { 0 };
	size_t n = (size_t)(s->chan * s->bytes);

	if (s->left < n || fread(b, 1, n, s->f) != n)
		return 0;
	if (s->left != UINT64_MAX)
		s->left -= n;
	for (int c = 0; c < s->chan; c++) {
		uint32_t u = le(b + c * s->bytes, s->bytes);

		if (s->isfloat)
			memcpy(&v[c], &u, 4);
		else if (s->bytes == 1)			/* unsigned */
			v[c] = ((float)u - 128) / 128;
		else
			v[c] = (float)(int32_t)(u << (32 - 8 * s->bytes)) /
			    2147483648.0f;
	}
	out[0] = v[0];
	out[1] = s->chan == 1 ? v[0] : v[1];
	return 1;
}

/* ---- to 44.1 kHz: a windowed sinc, 256 steps between two samples ---- */

#define HALF	16
#define PHASES	256
static float fir[PHASES + 1][2 * HALF];

static void
fir_init(double rate)
{
	double cut = rate > OUT_RATE ? OUT_RATE / rate : 1;

	cut *= 0.95;
	for (int p = 0; p <= PHASES; p++) {
		double sum = 0;

		for (int i = 0; i < 2 * HALF; i++) {
			double x = i - HALF + 1 - (double)p / PHASES;
			double w = 0.5 + 0.5 * cos(M_PI * x / HALF);
			double y = x == 0 ? cut :
			    sin(M_PI * x * cut) / (M_PI * x);

			fir[p][i] = (float)(fabs(x) >= HALF ? 0 : y * w);
			sum += fir[p][i];
		}
		for (int i = 0; i < 2 * HALF; i++)
			fir[p][i] /= (float)sum;
	}
}

static int16_t
clip(float v)
{
	v *= 32768;
	return v > 32767 ? 32767 : v < -32768 ? -32768 : (int16_t)lrintf(v);
}

static void
put(int fd, const void *buf, size_t n)
{
	const char *p = buf;

	while (n > 0) {
		ssize_t w = write(fd, p, n);

		if (w < 0 && errno == EINTR)
			continue;
		if (w < 0)
			errx(1, errno == EIO ? "the speaker went away" : "%s",
			    strerror(errno));
		p += w;
		n -= (size_t)w;
	}
}

static void
play(struct snd *s, int fd)
{
	int16_t out[2048];
	float h[2][4 * HALF] = { { 0 } }, x[2];	/* the last samples, twice */
	int n = 0, at = 0, tail = HALF;
	double pos = 0, step = (double)s->rate / OUT_RATE;

	if (s->rate == OUT_RATE) {
		while (frame(s, x)) {
			out[n++] = clip(x[0]);
			out[n++] = clip(x[1]);
			if (n == 2048) {
				put(fd, out, sizeof(out));
				n = 0;
			}
		}
		put(fd, out, (size_t)n * 2);
		return;
	}
	fir_init(s->rate);
	for (int fill = HALF;;) {
		int more = frame(s, x);

		if (!more) {
			if (tail-- == 0)
				break;
			x[0] = x[1] = 0;
		}
		for (int c = 0; c < 2; c++)
			h[c][at] = h[c][at + 2 * HALF] = x[c];
		at = (at + 1) % (2 * HALF);
		if (fill > 0 && fill-- > 0)
			continue;
		/* output that falls between the two samples in the middle */
		for (; pos < 1; pos += step) {
			double ph = pos * PHASES;
			int p = (int)ph;
			float k = (float)(ph - p), y[2] = { 0, 0 };

			for (int i = 0; i < 2 * HALF; i++) {
				float t = fir[p][i] +
				    k * (fir[p + 1][i] - fir[p][i]);

				y[0] += t * h[0][at + i];
				y[1] += t * h[1][at + i];
			}
			out[n++] = clip(y[0]);
			out[n++] = clip(y[1]);
			if (n == 2048) {
				put(fd, out, sizeof(out));
				n = 0;
			}
		}
		pos -= 1;
	}
	put(fd, out, (size_t)n * 2);
}

int
main(int argc, char **argv)
{
	struct snd s = { .rate = OUT_RATE, .chan = 2, .bytes = 2 };
	const char *me = strrchr(argv[0], '/'), *dev = "/dev/audio0";
	int c, raw = 0, fd;

	if (strcmp(me ? me + 1 : argv[0], "volume") == 0)
		return volume(argc, argv);
	while ((c = getopt(argc, argv, "c:f:r:")) != -1)
		switch (c) {
		case 'c': s.chan = atoi(optarg); raw = 1; break;
		case 'f': dev = optarg; break;
		case 'r': s.rate = atoi(optarg); raw = 1; break;
		default:
		usage:
			fprintf(stderr, "usage: play [-f device] file.wav ...\n"
			    "       play [-f device] -c channels -r rate "
			    "[file ...]	(raw, 16 bit)\n");
			return 1;
		}
	if (raw && (s.chan < 1 || s.chan > 8 || s.rate < 1000 ||
	    s.rate > 384000))
		goto usage;
	argc -= optind;
	argv += optind;
	if ((fd = open(dev, O_WRONLY | O_CREAT | O_TRUNC, 0644)) < 0)
		errx(1, errno == ENXIO ? "no speaker is connected" : "%s: %s",
		    dev, strerror(errno));
	do {
		s.name = argc > 0 ? *argv : "standard input";
		s.f = argc > 0 && strcmp(*argv, "-") ? fopen(*argv, "r") :
		    stdin;
		if (s.f == NULL)
			err(1, "%s", s.name);
		s.left = UINT64_MAX;
		if (!raw)
			wav_open(&s);
		play(&s, fd);
		if (s.f != stdin)
			fclose(s.f);
		argv++;
	} while (--argc > 0);
	return 0;
}
