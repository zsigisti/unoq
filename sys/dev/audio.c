/*
 * audio(4): /dev/audio0, playing only, with OpenBSD's interface
 * (sys/audioio.h).  There is no codec behind it: a daemon that has a
 * loudspeaker (btd, for Bluetooth) takes the sound from /dev/audiosink.
 *
 * Each open is a stream of its own and all of them are mixed.  The format
 * is always 44.1 kHz, stereo, 16 bit: AUDIO_SETPAR changes nothing and
 * AUDIO_GETPAR tells, which is how audio(4) treats what hardware cannot do.
 * /dev/audioctl0 has the volume, as mixer(4) controls "outputs.master" and
 * "outputs.master.mute".
 *
 * Without a loudspeaker an open fails with ENXIO, and streams that lose it
 * fail with EIO, so nobody waits for sound that will never play.
 */
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/conf.h>
#include <sys/uio.h>
#include <sys/poll.h>
#include <sys/fcntl.h>
#include <sys/filio.h>
#include <sys/malloc.h>
#include <sys/mutex.h>
#include <sys/rwlock.h>
#include <sys/stat.h>
#include <sys/vnode.h>
#include <sys/wait.h>
#include <sys/audioio.h>
#include <sys/audiosink.h>
#include <machine/cpu.h>

#define RATE		44100
#define FRAME		4			/* bytes: 2 channels, 16 bit */
#define ROUND		882			/* frames per block, 20 ms */
#define NBLKS		18
#define BUFSZ		(NBLKS * ROUND * FRAME)	/* 360 ms */
#define PREFILL		(3 * ROUND * FRAME)	/* before the first sound */
#define PREFILL_NS	50000000ULL		/* ... or this long after it */
#define NSTREAM		16
#define MIXMAX		4096			/* bytes the sink gets at once */

/* the node an open came through; the unit above it tells opens apart */
#define KIND(dev)	(minor(dev) & ((1 << CLONE_SHIFT) - 1))
#define DEV_SINK	1
#define DEV_CTL		2

struct stream {
	int		 unit;
	uint8_t		*buf;
	size_t		 rd, len;	/* what is queued; au_mtx */
	int		 running;	/* plays; else it fills up first */
	int		 stopped;	/* AUDIO_STOP: until AUDIO_START */
	int		 draining;
	int		 dead;		/* the loudspeaker went away */
	uint64_t	 since;		/* when the first byte came */
	uint32_t	 pos, xrun;
	struct rwlock	 wlock;		/* one writer at a time */
	void		*sel;
};

static struct mutex	 au_mtx = MUTEX_INITIALIZER_FLAGS(IPL_NONE, "audio", 0);
static struct stream	*streams[NSTREAM];
static int		 sink_open, sink_ready;
static void		*sink_sel;
static struct rwlock	 sink_lock = RWLOCK_INITIALIZER("audiosink");
static int		 volume = 128, mute;	/* 0-255; see volume(1) */

/* quadratic: half the slider sounds like about half as loud; 32768 is 1 */
static int
gain(void)
{
	return mute ? 0 : (volume * volume * 32768 + 32512) / (255 * 255);
}

static struct stream *
stream_of(dev_t dev)
{
	unsigned unit = minor(dev) >> CLONE_SHIFT;

	MUTEX_ASSERT_LOCKED(&au_mtx);
	for (int i = 0; i < NSTREAM; i++)
		if (streams[i] != NULL && streams[i]->unit == (int)unit)
			return streams[i];
	return NULL;
}

/* is there something for the sink to play? */
static int
sound_pending(void)
{
	for (int i = 0; i < NSTREAM; i++)
		if (streams[i] != NULL && !streams[i]->stopped &&
		    streams[i]->len >= FRAME)
			return 1;
	return 0;
}

static void
sink_gone(void)
{
	MUTEX_ASSERT_LOCKED(&au_mtx);
	sink_ready = 0;
	for (int i = 0; i < NSTREAM; i++)
		if (streams[i] != NULL) {
			streams[i]->dead = 1;
			streams[i]->len = 0;
			wakeup(streams[i]);
			selwakeup(&streams[i]->sel);
		}
}

/* ---- the sink ---- */

/* Mix up to n bytes; what a stream is short of is silence.  sink_lock too. */
static size_t
mix(int16_t *out, size_t n)
{
	static int32_t sum[MIXMAX / 2];
	size_t got = 0;
	int g = gain();
	uint64_t now = nsecuptime();

	MUTEX_ASSERT_LOCKED(&au_mtx);
	memset(sum, 0, sizeof(sum));
	for (int i = 0; i < NSTREAM; i++) {
		struct stream *s = streams[i];
		size_t k;

		if (s == NULL || s->stopped || s->len < FRAME)
			continue;
		if (!s->running && s->len < PREFILL && !s->draining &&
		    now - s->since < PREFILL_NS) {
			got = n;	/* soon: keep the sink going */
			continue;
		}
		s->running = 1;
		k = MIN(n, s->len) & ~(size_t)(FRAME - 1);
		for (size_t o = 0; o < k; o += 2) {
			sum[o / 2] += *(int16_t *)(s->buf + s->rd);
			s->rd = (s->rd + 2) % BUFSZ;
		}
		s->len -= k;
		s->pos += k;
		if (k < n) {
			s->running = 0;		/* fill up again first */
			if (!s->draining)
				s->xrun += n - k;
		}
		got = n;
		wakeup(s);
		selwakeup(&s->sel);
	}
	for (size_t o = 0; o < got / 2; o++) {
		int64_t v = ((int64_t)sum[o] * g) >> 15;

		out[o] = v > 32767 ? 32767 : v < -32768 ? -32768 : (int16_t)v;
	}
	return got;
}

static int
sink_read(struct uio *uio, int ioflag)
{
	static int16_t buf[MIXMAX / 2];		/* sink_lock */
	size_t n = MIN(uio->uio_resid, MIXMAX) & ~(size_t)(FRAME - 1);
	int err;

	if (n == 0)
		return EINVAL;
	rw_enter_write(&sink_lock);
	mtx_enter(&au_mtx);
	n = mix(buf, n);
	mtx_leave(&au_mtx);
	err = n == 0 ? EAGAIN : uiomove(buf, n, uio);
	rw_exit_write(&sink_lock);
	return err;
}

/* ---- streams ---- */

static int
stream_open(dev_t dev, int flags)
{
	struct stream *s;
	int i;

	if (!(flags & FWRITE))
		return ENXIO;			/* nothing to record from */
	s = malloc(sizeof(*s), M_DEVBUF, M_WAITOK | M_ZERO);
	s->buf = malloc(BUFSZ, M_DEVBUF, M_WAITOK);
	s->unit = minor(dev) >> CLONE_SHIFT;
	rw_init(&s->wlock, "audiow");
	mtx_enter(&au_mtx);
	for (i = 0; i < NSTREAM && streams[i] != NULL; i++)
		;
	if (sink_ready && i < NSTREAM) {
		streams[i] = s;
		mtx_leave(&au_mtx);
		return 0;
	}
	i = sink_ready ? EBUSY : ENXIO;
	mtx_leave(&au_mtx);
	free(s->buf, M_DEVBUF, BUFSZ);
	free(s, M_DEVBUF, sizeof(*s));
	return i;
}

/*
 * The last close: play what is queued, but do not wait for ever.  Whoever
 * killed the program wants it to end, and the sound with it.
 */
static int
stream_close(dev_t dev)
{
	struct process *pr = curproc->p_p;
	struct stream *s;
	int err = 0, left = 3 * hz, before;
	int killed = (pr->ps_flags & PS_EXITING) && WTERMSIG(pr->ps_xstat);

	mtx_enter(&au_mtx);
	if ((s = stream_of(dev)) == NULL) {
		mtx_leave(&au_mtx);
		return 0;
	}
	s->draining = 1;
	if (sound_pending())
		selwakeup(&sink_sel);
	while (!killed && !s->dead && !s->stopped && s->len >= FRAME && err == 0 &&
	    left > 0) {
		before = ticks;
		err = msleep(s, &au_mtx, PCATCH, "audrain", left);
		if (err == EWOULDBLOCK)
			break;
		left -= ticks - before;
	}
	for (int i = 0; i < NSTREAM; i++)
		if (streams[i] == s)
			streams[i] = NULL;
	mtx_leave(&au_mtx);
	free(s->buf, M_DEVBUF, BUFSZ);
	free(s, M_DEVBUF, sizeof(*s));
	return 0;
}

static int
stream_write(dev_t dev, struct uio *uio, int ioflag)
{
	struct stream *s;
	size_t done = 0;
	int err = 0;

	mtx_enter(&au_mtx);
	s = stream_of(dev);		/* the open file keeps it */
	mtx_leave(&au_mtx);
	if (s == NULL)
		return EIO;
	if ((err = rw_enter(&s->wlock, RW_WRITE | RW_INTR)) != 0)
		return err;
	while (uio->uio_resid > 0 && err == 0) {
		size_t at, k;

		mtx_enter(&au_mtx);
		while (!s->dead && s->len == BUFSZ && err == 0) {
			if (ioflag & IO_NDELAY)
				err = EWOULDBLOCK;
			else
				err = msleep(s, &au_mtx, PCATCH, "auwrite", 0);
		}
		if (s->dead)
			err = EIO;
		if (err) {
			mtx_leave(&au_mtx);
			break;
		}
		at = (s->rd + s->len) % BUFSZ;
		k = MIN(BUFSZ - s->len, BUFSZ - at);
		k = MIN(k, uio->uio_resid);
		mtx_leave(&au_mtx);

		/* only this thread adds, and the sink stays below len */
		if ((err = uiomove(s->buf + at, k, uio)) != 0)
			break;
		done += k;
		mtx_enter(&au_mtx);
		if (!s->dead) {
			if (s->len < FRAME)
				s->since = nsecuptime();
			s->len += k;
			if (!s->stopped)
				selwakeup(&sink_sel);
		}
		mtx_leave(&au_mtx);
	}
	rw_exit(&s->wlock);
	/* what went in counts, as for any write(2) cut short */
	return done > 0 && (err == EWOULDBLOCK || err == EINTR ||
	    err == ERESTART) ? 0 : err;
}

/* ---- volume ---- */

static int
mixer_devinfo(mixer_devinfo_t *d)
{
	int i = d->index;

	if (i < 0 || i > 2)
		return ENXIO;
	memset(d, 0, sizeof(*d));
	d->index = i;
	d->prev = d->next = AUDIO_MIXER_LAST;
	switch (i) {
	case 0:
		d->type = AUDIO_MIXER_CLASS;
		strlcpy(d->label.name, AudioCoutputs, sizeof(d->label.name));
		break;
	case 1:
		d->type = AUDIO_MIXER_VALUE;
		d->next = 2;
		strlcpy(d->label.name, AudioNmaster, sizeof(d->label.name));
		strlcpy(d->un.v.units.name, AudioNvolume,
		    sizeof(d->un.v.units.name));
		d->un.v.num_channels = 1;
		break;
	case 2:
		d->type = AUDIO_MIXER_ENUM;
		d->prev = 1;
		strlcpy(d->label.name, AudioNmute, sizeof(d->label.name));
		d->un.e.num_mem = 2;
		strlcpy(d->un.e.member[0].label.name, AudioNoff,
		    sizeof(d->un.e.member[0].label.name));
		strlcpy(d->un.e.member[1].label.name, AudioNon,
		    sizeof(d->un.e.member[1].label.name));
		d->un.e.member[1].ord = 1;
		break;
	}
	return 0;
}

static int
mixer_get(mixer_ctrl_t *c)
{
	if (c->dev == 1 && c->type == AUDIO_MIXER_VALUE) {
		c->un.value.num_channels = 1;
		c->un.value.level[0] = (u_char)volume;
	} else if (c->dev == 2 && c->type == AUDIO_MIXER_ENUM)
		c->un.ord = mute;
	else
		return EINVAL;
	return 0;
}

static int
mixer_set(const mixer_ctrl_t *c)
{
	if (c->dev == 1 && c->type == AUDIO_MIXER_VALUE &&
	    (c->un.value.num_channels == 1 || c->un.value.num_channels == 2))
		volume = c->un.value.level[0];
	else if (c->dev == 2 && c->type == AUDIO_MIXER_ENUM &&
	    (c->un.ord == 0 || c->un.ord == 1))
		mute = c->un.ord;
	else
		return EINVAL;
	return 0;
}

/* ---- the device ---- */

static int
audio_open(dev_t dev, int flags, struct proc *p)
{
	int err = 0;

	switch (KIND(dev)) {
	case DEV_CTL:
		return 0;
	case DEV_SINK:
		mtx_enter(&au_mtx);
		if (sink_open)
			err = EBUSY;
		sink_open = 1;
		mtx_leave(&au_mtx);
		return err;
	}
	return KIND(dev) == 0 ? stream_open(dev, flags) : ENXIO;
}

static int
audio_close(dev_t dev, int flags, struct proc *p)
{
	if (KIND(dev) == DEV_SINK) {
		mtx_enter(&au_mtx);
		sink_gone();
		sink_open = 0;
		mtx_leave(&au_mtx);
	} else if (KIND(dev) == 0)
		return stream_close(dev);
	return 0;
}

static int
audio_read(dev_t dev, struct uio *uio, int ioflag)
{
	return KIND(dev) == DEV_SINK ? sink_read(uio, ioflag) : ENXIO;
}

static int
audio_write(dev_t dev, struct uio *uio, int ioflag)
{
	return KIND(dev) == 0 ? stream_write(dev, uio, ioflag) :
	    ENXIO;
}

static int
audio_ioctl(dev_t dev, u_long cmd, void *data, int fflag, struct proc *p)
{
	struct stream *s = NULL;
	int err = 0, on;

	if (cmd == FIONBIO || cmd == FIOASYNC)
		return 0;
	if (KIND(dev) == DEV_SINK) {
		if (cmd != AUDIOSINK_READY)
			return ENOTTY;
		on = *(int *)data;
		mtx_enter(&au_mtx);
		if (on)
			sink_ready = 1;
		else if (sink_ready)
			sink_gone();
		mtx_leave(&au_mtx);
		return 0;
	}

	mtx_enter(&au_mtx);
	if (KIND(dev) != DEV_CTL && (s = stream_of(dev)) == NULL) {
		mtx_leave(&au_mtx);
		return EIO;
	}
	switch (cmd) {
	case AUDIO_GETDEV: {
		struct audio_device *d = data;

		memset(d, 0, sizeof(*d));
		strlcpy(d->name, "unoq", sizeof(d->name));
		strlcpy(d->config, sink_ready ? "ready" : "no output",
		    sizeof(d->config));
		break;
	}
	case AUDIO_GETPAR:
	case AUDIO_SETPAR: {
		struct audio_swpar *ap = data;

		memset(ap, 0, sizeof(*ap));
		ap->sig = ap->le = ap->msb = 1;
		ap->bits = 16;
		ap->bps = 2;
		ap->rate = RATE;
		ap->pchan = 2;
		ap->nblks = NBLKS;
		ap->round = ROUND;
		break;
	}
	case AUDIO_GETSTATUS: {
		struct audio_status *st = data;

		memset(st, 0, sizeof(*st));
		st->mode = AUMODE_PLAY;
		st->pause = s != NULL && s->stopped;
		st->active = s != NULL ? s->running : sound_pending();
		break;
	}
	case AUDIO_GETPOS: {
		struct audio_pos *ps = data;

		if (s == NULL) {
			err = ENOTTY;
			break;
		}
		memset(ps, 0, sizeof(*ps));
		ps->play_pos = s->pos;
		ps->play_xrun = s->xrun;
		break;
	}
	case AUDIO_START:
	case AUDIO_STOP:
		if (s == NULL) {
			err = ENOTTY;
			break;
		}
		s->stopped = cmd == AUDIO_STOP;
		if (s->stopped) {		/* at once, as audio(4) does */
			s->len = 0;
			s->running = 0;
			wakeup(s);
			selwakeup(&s->sel);
		} else if (s->len >= FRAME) {
			s->since = nsecuptime();
			selwakeup(&sink_sel);
		}
		break;
	case AUDIO_MIXER_DEVINFO:
		err = mixer_devinfo(data);
		break;
	case AUDIO_MIXER_READ:
		err = mixer_get(data);
		break;
	case AUDIO_MIXER_WRITE:
		err = fflag & FWRITE ? mixer_set(data) : EBADF;
		break;
	default:
		err = ENOTTY;
	}
	mtx_leave(&au_mtx);
	return err;
}

static int
audio_poll(dev_t dev, int events, struct proc *p)
{
	struct stream *s;
	int re = 0;

	mtx_enter(&au_mtx);
	if (KIND(dev) == DEV_SINK) {
		if (events & (POLLIN | POLLRDNORM)) {
			if (sound_pending())
				re = events & (POLLIN | POLLRDNORM);
			else
				selrecord(&sink_sel);
		}
	} else if ((s = stream_of(dev)) == NULL)
		re = POLLERR;
	else if (s->dead)
		re = POLLHUP;
	else if (events & (POLLOUT | POLLWRNORM)) {
		/* a whole block, so that nobody writes in crumbs */
		if (BUFSZ - s->len >= ROUND * FRAME)
			re = events & (POLLOUT | POLLWRNORM);
		else
			selrecord(&s->sel);
	}
	mtx_leave(&au_mtx);
	return re;
}

static const struct cdevsw audio_sw = {
	"audio", audio_open, audio_close, audio_read, audio_write,
	audio_ioctl, audio_poll, NULL, NULL
};

/* once /dev exists */
void
audio_mknodes(void)
{
	void make_node(const char *, enum vtype, mode_t, dev_t);

	cdev_register(CDEV_AUDIO, &audio_sw);
	cdev_setclone(CDEV_AUDIO);
	make_node("/dev/audio0", VCHR, 0666, makedev(CDEV_AUDIO, 0));
	make_node("/dev/audioctl0", VCHR, 0666, makedev(CDEV_AUDIO, DEV_CTL));
	make_node("/dev/audiosink", VCHR, 0600, makedev(CDEV_AUDIO, DEV_SINK));
}
