/*
 * btd: sound to a speaker: A2DP over AVDTP, coded as SBC.  We offer the
 * stream; the speaker may also set it up from its side.
 * MIT license, see LICENSE.
 */
#include <stdlib.h>
#include <string.h>
#include "br.h"
#include "sbc.h"

#define RATE	44100
#define SEID	1			/* our end point's number */

/* AVDTP signals */
enum { DISCOVER = 1, GET_CAPS, SET_CONFIG, GET_CONFIG, RECONFIG, OPEN, START,
	CLOSE, SUSPEND, ABORT, GET_ALL_CAPS = 12, DELAY_REPORT };

struct av {
	struct link *link;
	struct chan *sig, *media;
	enum { A_NONE, A_ASKING, A_CONFIGURED, A_OPEN, A_STARTING, A_PLAYING,
		A_STOPPING } st;
	uint8_t	 label, waiting;	/* our request, and its signal */
	uint8_t	 eps[16];		/* its end points that take sound */
	int	 nep, ep;
	uint8_t	 seid;			/* the one we use */
	uint8_t	 cfg[4];		/* SBC settings */
	struct sbc sbc;
	uint16_t seq;
	uint32_t time;			/* samples sent */
	int64_t	 t0;			/* when sample 0 was due */
	int64_t	 idle;			/* no sound since */
	unsigned late;			/* times the radio fell behind */
};

/* ---- the sound to play: a ring, filled by one client ---- */

static uint8_t ring[4 * 16384];		/* 0.37 s */
static size_t rget, rlen;
static int playing, ending;

static void tick(void *);
static void snd_sync(void);
static void av_ask(struct av *, uint8_t, const uint8_t *, size_t);

static struct av *
av_now(void)
{
	for (struct link *l = links; l; l = l->next)
		if (l->av && !l->dead && l->av->st >= A_OPEN)
			return l->av;
	return NULL;
}

int
av_ready(struct link *l)
{
	return l->av == NULL || l->av->st < A_OPEN ? 0 :
	    l->av->st == A_PLAYING ? 2 : 1;
}

static void
av_start(struct av *a)
{
	uint8_t b = (uint8_t)(a->seid << 2);

	if (a->st != A_OPEN || a->waiting)
		return;
	a->st = A_STARTING;
	av_ask(a, START, &b, 1);
	snd_sync();
}

/* tell /dev/audio0 whether it has a speaker, and whether to call us */
static void
snd_sync(void)
{
	struct av *a = av_now();

	snd_state(a != NULL, a != NULL && a->st == A_OPEN && !a->waiting);
}

/* it has sound and the speaker rests */
void
snd_wanted(void)
{
	struct av *a = av_now();

	if (a != NULL)
		av_start(a);
}

int
play_begin(void)
{
	struct av *a = av_now();

	if (a == NULL || playing)
		return -1;
	playing = 1;
	ending = 0;
	rget = rlen = 0;
	av_start(a);
	return 0;
}

size_t
play_room(void)
{
	return sizeof(ring) - rlen;
}

void
play_write(const uint8_t *p, size_t n)
{
	while (n > 0 && rlen < sizeof(ring)) {
		size_t at = (rget + rlen) % sizeof(ring);
		size_t k = sizeof(ring) - at;

		if (k > sizeof(ring) - rlen)
			k = sizeof(ring) - rlen;
		if (k > n)
			k = n;
		memcpy(ring + at, p, k);
		rlen += k;
		p += k;
		n -= k;
	}
}

void
play_end(void)
{
	ending = 1;
}

void
play_abort(void)
{
	playing = ending = 0;
	rlen = 0;
}

static void
play_stop(const char *err)
{
	if (!playing)
		return;
	play_abort();
	ctl_play_done(err);
}

/* one frame's worth; what is missing is silence.  0: nothing at all */
static int
take(int16_t *pcm)
{
	size_t n = 4 * SBC_SAMPLES;
	uint8_t *o = (uint8_t *)pcm;

	/* btctl play goes first: /dev/audio0 waits until it is done */
	if (!playing && snd_read(pcm, n))
		return 1;
	if (!playing || (rlen < n && !ending) || rlen == 0) {
		memset(pcm, 0, n);
		return 0;
	}
	if (rlen < n)
		memset(o, 0, n);
	for (size_t i = 0; i < n && rlen > 0; i++) {
		o[i] = ring[rget];
		rget = (rget + 1) % sizeof(ring);
		rlen--;
	}
	return 1;
}

static void
stream_start(struct av *a)
{
	if (a->media == NULL) {
		br_close(a->link);
		return;
	}
	a->st = A_PLAYING;
	a->t0 = now_ms();
	a->time = 0;
	a->idle = 0;
	a->late = 0;
	sbc_init(&a->sbc, RATE, a->cfg[3]);
	bdbg("stream started, bitpool %d", a->cfg[3]);
	tick(a);
}

/*
 * Send what is due.  The speaker gets 150 ms ahead of time, which hides the
 * radio's bad moments; if it falls further behind, the clock starts again.
 */
static void
tick(void *arg)
{
	struct av *a = arg;
	uint8_t pkt[BR_MTU + 100];
	int16_t pcm[2 * SBC_SAMPLES];
	size_t frame = sbc_size(&a->sbc), max = a->media ? a->media->mtu : 0;
	int64_t now = now_ms(), due;
	int per;

	if (a->st != A_PLAYING || a->media == NULL)
		return;
	timer_set(tick, a, 10);
	if (max > sizeof(pkt))
		max = sizeof(pkt);
	per = (int)((max - 13) / frame);
	if (per < 1) {
		blog("the speaker's packets are too small");
		br_close(a->link);
		return;
	}
	if (per > 15)
		per = 15;
	due = (now - a->t0 + 150) * RATE / 1000;
	if (due - a->time > RATE / 2) {
		a->late++;
		a->t0 = now;
		a->time = 0;
		due = 150 * RATE / 1000;
	}
	while (due - a->time >= per * SBC_SAMPLES) {
		size_t n = 13;
		int sound = 0;
		static uint32_t stamp;

		if (a->link->queued > 6)
			break;		/* the radio is busy */
		pkt[0] = 0x80;
		pkt[1] = 0x60;
		pkt[2] = (uint8_t)(a->seq >> 8);
		pkt[3] = (uint8_t)a->seq++;
		for (int i = 0; i < 4; i++)
			pkt[4 + i] = (uint8_t)(stamp >> (24 - 8 * i));
		memcpy(pkt + 8, "\0\0\0\1", 4);
		pkt[12] = (uint8_t)per;
		for (int i = 0; i < per; i++) {
			sound |= take(pcm);
			n += sbc_encode(&a->sbc, pcm, pkt + n);
		}
		chan_send(a->media, pkt, n);
		a->time += (uint32_t)(per * SBC_SAMPLES);
		stamp += (uint32_t)(per * SBC_SAMPLES);
		if (sound)
			a->idle = 0;
		else if (a->idle == 0)
			a->idle = now;
	}
	if (playing && !ending)
		ctl_play_room();
	if (playing && ending && rlen == 0)
		play_stop(NULL);
	/* a pause keeps the stream for a while, then the radio rests */
	if (!playing && a->idle && now - a->idle > 3000 && !a->waiting) {
		uint8_t b = (uint8_t)(a->seid << 2);

		if (a->late)
			blog("the radio fell behind %u times", a->late);
		a->st = A_STOPPING;
		av_ask(a, SUSPEND, &b, 1);
	}
}

/* ---- AVDTP ---- */

static void
silent(void *arg)
{
	struct av *a = arg;

	blog("%s does not answer (%u)", addr_str(&a->link->addr), a->waiting);
	br_close(a->link);
}

static void
av_ask(struct av *a, uint8_t what, const uint8_t *d, size_t n)
{
	uint8_t b[32];

	a->label = (uint8_t)((a->label + 1) & 15);
	a->waiting = what;
	b[0] = (uint8_t)(a->label << 4);
	b[1] = what;
	if (n)
		memcpy(b + 2, d, n);
	chan_send(a->sig, b, 2 + n);
	timer_set(silent, a, 6000);
}

static void
begin(void *arg)
{
	struct av *a = arg;

	if (a->sig == NULL)		/* the speaker has not called us */
		a->sig = chan_open(a->link, PSM_AVDTP);
	else if (a->sig->open && a->st == A_NONE) {
		a->st = A_ASKING;
		av_ask(a, DISCOVER, NULL, 0);
	}
}

void
av_up(struct link *l)
{
	struct av *a = l->av;

	if (a == NULL) {
		if ((a = calloc(1, sizeof(*a))) == NULL)
			btd_restart("out of memory");
		a->link = l;
		l->av = a;
	}
	if (l->ours)
		begin(a);
	else
		timer_set(begin, a, 2000);
}

void
av_down(struct link *l)
{
	struct av *a = l->av;

	if (a == NULL)
		return;
	if (a->st >= A_OPEN)
		play_stop("the speaker went away");
	timer_del(tick, a);
	timer_del(begin, a);
	timer_del(silent, a);
	l->av = NULL;
	free(a);
	snd_sync();
}

/* the speaker opens a channel: first the one for signals, then the sound */
int
av_accept(struct link *l, uint16_t psm)
{
	struct av *a = l->av;

	(void)psm;
	if (a == NULL)
		return 0;
	return a->sig == NULL ||
	    (a->st == A_CONFIGURED && a->media == NULL);
}

void
av_opened(struct chan *c)
{
	struct av *a = c->link->av;

	if (a == NULL)
		return;
	if (a->sig == NULL || a->sig == c) {
		a->sig = c;
		if (c->ours)
			begin(a);
		else
			timer_set(begin, a, 2000);
		return;
	}
	a->media = c;
	a->st = A_OPEN;
	blog("sound: ready, 44.1 kHz stereo, SBC bitpool %d, %u byte packets",
	    a->cfg[3], c->mtu);
	ctl_event("sound ready");
	if (playing)
		av_start(a);
	snd_sync();
}

void
av_closed(struct chan *c)
{
	struct av *a = c->link->av;

	if (a == NULL || (a->sig != c && a->media != c))
		return;
	if (a->sig == c)
		a->sig = NULL;
	else
		a->media = NULL;
	if (a->st >= A_OPEN)
		play_stop("the speaker closed the stream");
	a->st = A_NONE;
	a->waiting = 0;
	timer_del(tick, a);
	timer_del(silent, a);
	snd_sync();
	br_close(c->link);		/* start over with a new link */
}

/* can the end point with these capabilities play what we make? */
static int
choose(struct av *a, const uint8_t *p, size_t n)
{
	for (size_t i = 0; i + 2 <= n && i + 2 + p[i + 1] <= n;
	    i += 2u + p[i + 1]) {
		const uint8_t *c = p + i + 4;

		if (p[i] != 7 || p[i + 1] < 6 || p[i + 2] >> 4 != 0 ||
		    p[i + 3] != 0)
			continue;	/* not sound in SBC */
		if ((c[0] & 0x21) != 0x21 || (c[1] & 0x15) != 0x15 ||
		    c[2] > 53 || c[3] < 2)
			return 0;
		a->cfg[0] = 0x21;	/* 44.1 kHz, joint stereo */
		a->cfg[1] = 0x15;	/* 16 blocks, 8 subbands, loudness */
		a->cfg[2] = c[2] < 2 ? 2 : c[2];
		a->cfg[3] = c[3] > 53 ? 53 : c[3];
		return 1;
	}
	return 0;
}

static void
next_ep(struct av *a)
{
	uint8_t b;

	if (a->ep >= a->nep) {
		blog("%s: no way to send it sound",
		    addr_str(&a->link->addr));
		return;
	}
	b = (uint8_t)(a->eps[a->ep] << 2);
	av_ask(a, GET_CAPS, &b, 1);
}

static void
answer(struct av *a, uint8_t what, int ok, const uint8_t *p, size_t n)
{
	uint8_t b[12];

	a->waiting = 0;
	timer_del(silent, a);
	if (!ok) {
		bdbg("signal %u refused", what);
		if (what == GET_CAPS) {
			a->ep++;
			next_ep(a);
		} else if (what == START) {
			a->st = A_OPEN;
			play_stop("the speaker refused to play");
			snd_state(0, 0);	/* or it would ask again */
			snd_sync();
		} else
			br_close(a->link);
		return;
	}
	switch (what) {
	case DISCOVER:
		a->nep = a->ep = 0;
		for (size_t i = 0; i + 2 <= n && a->nep < 16; i += 2)
			/* free, sound, a sink */
			if (!(p[i] & 2) && p[i + 1] >> 4 == 0 &&
			    (p[i + 1] & 8))
				a->eps[a->nep++] = p[i] >> 2;
		next_ep(a);
		break;
	case GET_CAPS:
		if (!choose(a, p, n)) {
			a->ep++;
			next_ep(a);
			break;
		}
		a->seid = a->eps[a->ep];
		b[0] = (uint8_t)(a->seid << 2);
		b[1] = SEID << 2;
		memcpy(b + 2, "\1\0\7\6\0\0", 6);
		memcpy(b + 8, a->cfg, 4);
		av_ask(a, SET_CONFIG, b, 12);
		break;
	case SET_CONFIG:
		a->st = A_CONFIGURED;
		b[0] = (uint8_t)(a->seid << 2);
		av_ask(a, OPEN, b, 1);
		break;
	case OPEN:
		chan_open(a->link, PSM_AVDTP);
		break;
	case START:
		stream_start(a);
		break;
	case SUSPEND:
		a->st = A_OPEN;
		if (playing)		/* someone came in the meantime */
			av_start(a);
		snd_sync();
		break;
	}
}

/* what the speaker asks of us */
static void
request(struct av *a, const uint8_t *q, size_t n)
{
	uint8_t what = q[1] & 0x3f, r[16];
	const uint8_t *p = q + 2;
	size_t len = 2;
	int err = 0;

	n -= 2;
	r[0] = (uint8_t)((q[0] & 0xf0) | 2);
	r[1] = what;
	if (what != DISCOVER && (n < 1 || (p[0] >> 2 != SEID &&
	    what != START && what != SUSPEND)))
		err = 0x12;		/* no such end point */
	else switch (what) {
	case DISCOVER:
		r[2] = (uint8_t)(SEID << 2 | (a->st >= A_CONFIGURED ? 2 : 0));
		r[3] = 0;
		len = 4;
		break;
	case GET_CAPS:
		memcpy(r + 2, "\1\0\7\6\0\0\x21\x15\2\x35", 10);
		len = 12;
		break;
	case SET_CONFIG:
		if (a->st >= A_CONFIGURED || a->waiting)
			err = 0x13;	/* in use */
		else if (n < 2 || !choose(a, p + 2, n - 2))
			err = 0x29;	/* unsupported */
		else {
			a->seid = p[1] >> 2;
			a->st = A_CONFIGURED;
			timer_del(begin, a);
		}
		if (err) {
			r[2] = 0;
			len = 3;
		}
		break;
	case GET_CONFIG:
		if (a->st < A_CONFIGURED) {
			err = 0x31;
			break;
		}
		memcpy(r + 2, "\1\0\7\6\0\0", 6);
		memcpy(r + 8, a->cfg, 4);
		len = 12;
		break;
	case OPEN:
		if (a->st != A_CONFIGURED)
			err = 0x31;
		break;
	case START:
		if (a->st != A_OPEN && a->st != A_STARTING) {
			err = 0x31;
			r[2] = p[0];
			len = 3;
		}
		break;
	case SUSPEND:
		if (a->st != A_PLAYING) {
			err = 0x31;
			r[2] = p[0];
			len = 3;
		}
		break;
	case CLOSE:
	case ABORT:
	case DELAY_REPORT:
		break;
	case GET_ALL_CAPS:
		/*
		 * A Sony SRS-XB12 that has just been switched on calls us and
		 * asks this.  Given an answer it waits for ever, deaf to our
		 * requests; told we do not know it, it leaves the rest to us.
		 */
		if (a->st == A_NONE) {
			timer_del(begin, a);
			timer_set(begin, a, 300);
		}
		/* FALLTHROUGH */
	default:
		r[0] = (uint8_t)((q[0] & 0xf0) | 1);
		chan_send(a->sig, r, 2);
		return;
	}
	if (err) {
		r[0] |= 1;		/* 3: refused */
		r[len++] = (uint8_t)err;
	}
	chan_send(a->sig, r, len);
	if (err)
		return;
	if (what == START && a->st == A_OPEN)
		stream_start(a);
	else if (what == SUSPEND) {
		a->st = A_OPEN;
		play_stop("the speaker paused");
		snd_state(0, 0);
		snd_sync();
	} else if (what == CLOSE || what == ABORT)
		br_close(a->link);
}

void
av_input(struct chan *c, const uint8_t *p, size_t n)
{
	struct av *a = c->link->av;

	if (a == NULL || c != a->sig || n < 2 || (p[0] & 0x0c))
		return;			/* nothing we need comes in parts */
	if ((p[0] & 3) == 0)
		request(a, p, n);
	else if (a->waiting && p[0] >> 4 == a->label &&
	    (p[1] & 0x3f) == a->waiting)
		answer(a, a->waiting, (p[0] & 3) == 2, p + 2, n - 2);
}
