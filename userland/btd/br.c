/*
 * btd: classic Bluetooth links: finding devices, pairing, keeping paired
 * speakers connected, and L2CAP's channels.  MIT license, see LICENSE.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "br.h"

struct link *links;
struct spk *spks;

static unsigned acl_mtu, acl_slots, slots_used;	/* 0: no classic radio */

static int inquiring, want_inquiry;
static enum { P_IDLE, P_PAGING } page;		/* one call at a time */
static bdaddr_t page_addr;
static int pairing;
static bdaddr_t pair_addr;
static char pair_name[40];
static struct spk *next_try;

#define ADDR_EQ(a, b)	(memcmp(a, b, 6) == 0)

/* ---- set-up ---- */

void
br_init(void)
{
	uint8_t r[8], name[248] = "unoq";
	size_t n = sizeof(r);

	if (hci_cmd(HCI_OP(4, 0x05), NULL, 0, r, &n) != 0 || n < 7 ||
	    get16(r) < 48 || get16(r + 3) == 0) {
		blog("no classic Bluetooth in this chip");
		return;
	}
	acl_mtu = get16(r);
	acl_slots = get16(r + 3);
	if (acl_mtu > 1024)
		acl_mtu = 1024;
	hci_cmd(HCI_OP(3, 0x13), name, sizeof(name), NULL, NULL);
	hci_cmd(HCI_OP(3, 0x24), "\x04\x01\x28", 3, NULL, NULL); /* audio source */
	hci_cmd(HCI_OP(3, 0x56), "\1", 1, NULL, NULL);	/* simple pairing */
	hci_cmd(HCI_OP(3, 0x7a), "\1", 1, NULL, NULL);	/* AES, if it can */
	hci_cmd(HCI_OP(3, 0x45), "\2", 1, NULL, NULL);	/* names in inquiry */
	hci_cmd(HCI_OP(2, 0x0f), "\1\0", 2, NULL, NULL); /* may switch roles */
}

/* ---- speakers we know ---- */

struct spk *
spk_find(const bdaddr_t *a)
{
	struct spk *s;

	for (s = spks; s && !ADDR_EQ(&s->addr, a); s = s->next)
		;
	return s;
}

void
spk_del(struct spk *s)
{
	struct link *l = br_link(&s->addr);

	if (l != NULL)
		br_close(l);
	if (next_try == s)
		next_try = NULL;
	for (struct spk **p = &spks; *p; p = &(*p)->next)
		if (*p == s) {
			*p = s->next;
			break;
		}
	explicit_bzero(s, sizeof(*s));
	free(s);
	br_update();
}

struct link *
br_link(const bdaddr_t *a)
{
	struct link *l;

	for (l = links; l && !ADDR_EQ(&l->addr, a); l = l->next)
		;
	return l;
}

static struct link *
by_handle(unsigned h)
{
	struct link *l;

	for (l = links; l && l->handle != (h & 0xfff); l = l->next)
		;
	return l;
}

/* ---- finding and calling ---- */

static void
retry(void *arg)
{
	(void)arg;
	br_update();
}

static void
page_done(int status, const uint8_t *p, size_t n, void *arg)
{
	(void)p, (void)n, (void)arg;
	if (status == 0)
		return;			/* a connection complete follows */
	page = P_IDLE;
	if (pairing)
		ctl_br_paired("cannot call it");
	timer_set(retry, NULL, 5000);
}

static void
call(const bdaddr_t *a)
{
	uint8_t b[13] = { 0 };

	page = P_PAGING;
	page_addr = *a;
	memcpy(b, a->b, 6);
	put16(b + 6, 0xcc18);		/* every packet type */
	b[8] = 1;			/* page scan repetition mode */
	hci_post(HCI_OP(1, 0x05), b, 13, page_done, NULL);
}

/* what the radio should be doing now */
void
br_update(void)
{
	static int listening;
	int known = 0;

	if (acl_slots == 0)
		return;
	timer_del(retry, NULL);
	for (struct spk *s = spks; s; s = s->next)
		known |= s->keep && !s->stale;
	if (known != listening) {	/* they may call us, too */
		uint8_t scan = known ? 2 : 0;

		hci_post(HCI_OP(3, 0x1a), &scan, 1, NULL, NULL);
		listening = known;
	}
	if (page != P_IDLE)
		return;
	if (want_inquiry != inquiring) {
		if (want_inquiry)	/* 10 s at most, no limit on answers */
			hci_post(HCI_OP(1, 0x01), "\x33\x8b\x9e\x08\0", 5,
			    NULL, NULL);
		else
			hci_post(HCI_OP(1, 0x02), NULL, 0, NULL, NULL);
		inquiring = want_inquiry;
	}
	if (inquiring)
		return;
	if (pairing) {
		if (br_link(&pair_addr) == NULL)
			call(&pair_addr);
		return;
	}
	/* one speaker at a time; those that are away take turns */
	if (links != NULL || !known)
		return;
	for (int round = 0; round < 2; round++) {
		struct spk *s = next_try ? next_try : spks;

		for (; s; s = s->next)
			if (s->keep && !s->stale) {
				next_try = s->next;
				call(&s->addr);
				return;
			}
		next_try = NULL;
	}
}

void
br_inquiry(int on)
{
	want_inquiry = on;
	br_update();
}

void
br_pair(const bdaddr_t *a, const char *name)
{
	struct link *l = br_link(a);

	pairing = 1;
	pair_addr = *a;
	strncpy(pair_name, name, sizeof(pair_name) - 1);
	if (l != NULL)
		br_close(l);		/* and again from the start */
	want_inquiry = 0;
	br_update();
}

void
br_pair_stop(void)
{
	struct link *l;

	if (!pairing)
		return;
	pairing = 0;
	if (page == P_PAGING && ADDR_EQ(&page_addr, &pair_addr))
		hci_post(HCI_OP(1, 0x08), pair_addr.b, 6, NULL, NULL);
	if (spk_find(&pair_addr) == NULL && (l = br_link(&pair_addr)) != NULL)
		br_close(l);
	br_update();
}

static void
pair_end(const char *err)
{
	pairing = 0;
	ctl_br_paired(err);
}

/* ---- links ---- */

void
br_close(struct link *l)
{
	uint8_t b[3];

	if (l->dead)
		return;
	l->dead = 1;
	put16(b, l->handle);
	b[2] = 0x13;
	hci_post(HCI_OP(1, 0x06), b, 3, NULL, NULL);
}

static void
authenticate(void *arg)
{
	struct link *l = arg;
	uint8_t b[2];

	if (l->dead || l->encrypted || l->asked_auth)
		return;
	l->asked_auth = 1;
	put16(b, l->handle);
	hci_post(HCI_OP(1, 0x11), b, 2, NULL, NULL);
}

/* a link that never got anywhere */
static void
link_stuck(void *arg)
{
	struct link *l = arg;

	if (l->encrypted)
		return;
	blog("%s: security set-up took too long", addr_str(&l->addr));
	br_close(l);
}

static void
link_up(const uint8_t *p)
{
	int ours = page == P_PAGING && ADDR_EQ(&page_addr, p + 3);
	struct link *l;

	if (ours)
		page = P_IDLE;
	if (p[0] != 0) {
		if (ours && pairing && ADDR_EQ(&pair_addr, p + 3))
			pair_end(p[0] == 0x04 ? "it does not answer" :
			    "it refused the connection");
		bdbg("no link to %s (%#x)", addr_str((const bdaddr_t *)(p + 3)),
		    p[0]);
		timer_set(retry, NULL, 10000);
		return;
	}
	if (p[9] != 1 || by_handle(get16(p + 1)) != NULL)
		return;
	if ((l = calloc(1, sizeof(*l))) == NULL)
		btd_restart("out of memory");
	l->handle = get16(p + 1) & 0xfff;
	memcpy(l->addr.b, p + 3, 6);
	l->ours = (uint8_t)ours;
	l->next = links;
	links = l;
	bdbg("classic link to %s, handle %u, %s", addr_str(&l->addr),
	    l->handle, ours ? "ours" : "theirs");
	timer_set(link_stuck, l, 30000);
	if (ours)
		authenticate(l);
	else				/* who calls usually does it */
		timer_set(authenticate, l, 1500);
}

static void
link_down(struct link *l, int why)
{
	struct spk *s = spk_find(&l->addr);

	l->dead = 1;
	for (struct link **q = &links; *q; q = &(*q)->next)
		if (*q == l) {
			*q = l->next;
			break;
		}
	slots_used -= l->inflight;
	timer_del(authenticate, l);
	timer_del(link_stuck, l);
	av_down(l);
	while (l->chans) {
		struct chan *c = l->chans;

		l->chans = c->next;
		free(c);
	}
	if (s != NULL && l->encrypted)
		blog("%s disconnected (%#x)", s->name, why);
	if (pairing && ADDR_EQ(&pair_addr, &l->addr) && l->asked_auth)
		pair_end("it hung up");
	free(l);
	br_flush();
	timer_set(retry, NULL, 3000);
}

static void
secured(struct link *l)
{
	struct spk *s = spk_find(&l->addr);

	if (l->encrypted)
		return;
	if (s == NULL) {
		br_close(l);
		return;
	}
	l->encrypted = 1;
	timer_del(link_stuck, l);
	blog("connected to %s", s->name);
	if (pairing && ADDR_EQ(&pair_addr, &l->addr))
		pair_end(NULL);
	av_up(l);
}

static void
auth_done(struct link *l, int status)
{
	struct spk *s = spk_find(&l->addr);
	uint8_t b[3];

	if (status == 0) {
		put16(b, l->handle);
		b[2] = 1;
		if (!l->encrypted)
			hci_post(HCI_OP(1, 0x13), b, 3, NULL, NULL);
		return;
	}
	if (l->encrypted)
		return;
	blog("%s: authentication failed (%#x)", addr_str(&l->addr), status);
	if (pairing && ADDR_EQ(&pair_addr, &l->addr))
		pair_end("pairing failed");
	else if (s != NULL && (status == 0x05 || status == 0x06)) {
		s->stale = 1;
		blog("%s no longer knows us: forget it and pair again",
		    s->name);
	}
	br_close(l);
}

static void
got_key(const uint8_t *p)
{
	struct spk *s = spk_find((const bdaddr_t *)p);
	int new = pairing && ADDR_EQ(&pair_addr, p);

	if (s == NULL && new) {
		if ((s = calloc(1, sizeof(*s))) == NULL)
			btd_restart("out of memory");
		memcpy(s->addr.b, p, 6);
		s->next = spks;
		spks = s;
	}
	if (s == NULL)
		return;
	if (new) {
		memcpy(s->name, pair_name, sizeof(s->name));
		if (s->name[0] == 0)
			strlcpy(s->name, addr_str(&s->addr), sizeof(s->name));
		s->keep = 1;
		s->stale = 0;
	}
	memcpy(s->key, p + 6, 16);
	if (p[22] != 6 || new)		/* 6: changed, of the same kind */
		s->keytype = p[22];
	s->have_key = 1;
	spk_save();
}

/* ---- events ---- */

static void
found(const uint8_t *a, const uint8_t *cod, const uint8_t *eir, size_t n,
    int rssi)
{
	char name[40] = "";

	for (size_t k = 0; k + 1 < n && eir[k] && k + 1 + eir[k] <= n;
	    k += 1u + eir[k])
		if (eir[k + 1] == 8 || eir[k + 1] == 9) {
			size_t len = eir[k] - 1u;

			if (len > sizeof(name) - 1)
				len = sizeof(name) - 1;
			for (size_t j = 0; j < len; j++)
				name[j] = eir[k + 2 + j] < ' ' ||
				    eir[k + 2 + j] == 0x7f ? '?' :
				    (char)eir[k + 2 + j];
			name[len] = 0;
		}
	ctl_br_seen((const bdaddr_t *)a, cod, name, rssi);
}

int
br_event(uint8_t code, const uint8_t *p, size_t n)
{
	uint8_t b[32];
	struct link *l;
	struct spk *s;

	switch (code) {
	case 0x01:			/* the inquiry is over */
		inquiring = 0;
		if (want_inquiry)
			br_update();
		return 1;
	case 0x02:
		if (n >= 15 && p[0] == 1)
			found(p + 1, p + 10, NULL, 0, 0);
		return 1;
	case 0x22:
		if (n >= 15 && p[0] == 1)
			found(p + 1, p + 9, NULL, 0, (int8_t)p[14]);
		return 1;
	case 0x2f:
		if (n >= 15 && p[0] == 1)
			found(p + 1, p + 9, p + 15, n - 15, (int8_t)p[14]);
		return 1;
	case 0x03:
		if (n >= 11)
			link_up(p);
		/* not answered: retry() calls again after a pause */
		if (p[0] == 0 || pairing || want_inquiry)
			br_update();
		return 1;
	case 0x04:			/* someone calls */
		if (n < 10)
			return 1;
		memcpy(b, p, 6);
		s = spk_find((const bdaddr_t *)p);
		if (p[9] == 1 && s != NULL && s->keep && links == NULL) {
			b[6] = 0;	/* we want to set the pace */
			hci_post(HCI_OP(1, 0x09), b, 7, NULL, NULL);
		} else {
			b[6] = 0x0f;
			hci_post(HCI_OP(1, 0x0a), b, 7, NULL, NULL);
		}
		return 1;
	case 0x05:
		if (n < 4 || (l = by_handle(get16(p + 1))) == NULL)
			return 0;
		if (p[0] == 0)
			link_down(l, p[3]);
		return 1;
	case 0x06:
		if (n >= 3 && (l = by_handle(get16(p + 1))) != NULL)
			auth_done(l, p[0]);
		return 1;
	case 0x08:
	case 0x30:
		if (n < 3 || (l = by_handle(get16(p + 1))) == NULL)
			return 0;
		if (p[0] == 0 && (code == 0x30 || (n >= 4 && p[3])))
			secured(l);
		else {
			blog("%s: no encryption (%#x)", addr_str(&l->addr),
			    p[0]);
			br_close(l);
		}
		return 1;
	case 0x16:			/* a PIN: from before 2007, no */
		if (n >= 6)
			hci_post(HCI_OP(1, 0x0e), p, 6, NULL, NULL);
		return 1;
	case 0x17:			/* do we have a key for it? */
		if (n < 6)
			return 1;
		s = spk_find((const bdaddr_t *)p);
		memcpy(b, p, 6);
		if (s != NULL && s->have_key &&
		    !(pairing && ADDR_EQ(&pair_addr, p))) {
			memcpy(b + 6, s->key, 16);
			hci_post(HCI_OP(1, 0x0b), b, 22, NULL, NULL);
			explicit_bzero(b, sizeof(b));
		} else
			hci_post(HCI_OP(1, 0x0c), b, 6, NULL, NULL);
		return 1;
	case 0x18:
		if (n >= 23)
			got_key(p);
		return 1;
	case 0x31:			/* pairing: what can we show? */
		if (n < 6)
			return 1;
		memcpy(b, p, 6);
		if (pairing && ADDR_EQ(&pair_addr, p)) {
			b[6] = 3;	/* nothing: speakers can't either */
			b[7] = 0;
			b[8] = 2;	/* keep the key; no one can compare */
			hci_post(HCI_OP(1, 0x2b), b, 9, NULL, NULL);
		} else {
			b[6] = 0x18;	/* not now */
			hci_post(HCI_OP(1, 0x34), b, 7, NULL, NULL);
		}
		return 1;
	case 0x33:
		if (n >= 6)
			hci_post(pairing && ADDR_EQ(&pair_addr, p) ?
			    HCI_OP(1, 0x2c) : HCI_OP(1, 0x2d), p, 6, NULL,
			    NULL);
		return 1;
	case 0x34:			/* a number to type in: we can't */
		if (n >= 6)
			hci_post(HCI_OP(1, 0x2f), p, 6, NULL, NULL);
		return 1;
	}
	return 0;
}

/* ---- packets ---- */

struct frag {
	struct frag *next;
	uint16_t handle;
	size_t	 n;
	uint8_t	 b[];
};
static struct frag *fragq, **fragtail = &fragq;

void
br_flush(void)
{
	while (fragq != NULL) {
		struct frag *f = fragq;
		struct link *l = by_handle(f->handle);

		if (l != NULL && slots_used >= acl_slots)
			return;
		if ((fragq = f->next) == NULL)
			fragtail = &fragq;
		if (l != NULL) {
			slots_used++;
			l->inflight++;
			l->queued--;
			if (h4_send(H4_ACL, f->b, f->n) < 0)
				btd_restart("cannot send to the chip");
		}
		free(f);
	}
}

int
br_sent(uint16_t h, unsigned k)
{
	struct link *l = by_handle(h);

	if (l == NULL)
		return 0;
	if (k > l->inflight)
		k = l->inflight;
	l->inflight -= k;
	slots_used -= k;
	br_flush();
	return 1;
}

/* with -v: what goes over the air, but not the sound */
static void
trace(const char *way, unsigned cid, const uint8_t *p, size_t n)
{
	char t[3 * 24 + 1] = "";

	if (n > 200)
		return;
	for (size_t i = 0; i < n && i < 24; i++)
		snprintf(t + 3 * i, 4, " %02x", p[i]);
	bdbg("%s %#x:%s", way, cid, t);
}

static void
send_cid(struct link *l, uint16_t cid, const uint8_t *data, size_t n)
{
	uint8_t head[4];
	size_t at = 0, total = n + 4;

	if (l->dead)
		return;
	trace("->", cid, data, n);
	put16(head, (unsigned)n);
	put16(head + 2, cid);
	while (at < total) {
		size_t k = total - at < acl_mtu ? total - at : acl_mtu;
		struct frag *f = malloc(sizeof(*f) + 4 + k);

		if (f == NULL)
			btd_restart("out of memory");
		f->next = NULL;
		f->handle = l->handle;
		f->n = 4 + k;
		put16(f->b, l->handle | (at ? 1u : 2u) << 12);
		put16(f->b + 2, (unsigned)k);
		for (size_t i = 0; i < k; i++)
			f->b[4 + i] = at + i < 4 ? head[at + i] :
			    data[at + i - 4];
		at += k;
		l->queued++;
		*fragtail = f;
		fragtail = &f->next;
	}
	br_flush();
}

/* ---- channels ---- */

static uint8_t
sig(struct link *l, uint8_t code, uint8_t id, const uint8_t *d, size_t n)
{
	uint8_t b[64];

	if (id == 0 && (id = ++l->id) == 0)
		id = l->id = 1;
	if (n > sizeof(b) - 4)
		return id;
	b[0] = code;
	b[1] = id;
	put16(b + 2, (unsigned)n);
	if (n)
		memcpy(b + 4, d, n);
	send_cid(l, 1, b, 4 + n);
	return id;
}

static struct chan *
chan_new(struct link *l, uint16_t psm)
{
	struct chan *c = calloc(1, sizeof(*c)), *o;
	uint16_t id = 0x40;

	if (c == NULL)
		btd_restart("out of memory");
again:
	for (o = l->chans; o; o = o->next)
		if (o->lcid == id) {
			id++;
			goto again;
		}
	c->link = l;
	c->psm = psm;
	c->lcid = id;
	c->mtu = 672;
	c->next = l->chans;
	return l->chans = c;
}

struct chan *
chan_open(struct link *l, uint16_t psm)
{
	struct chan *c = chan_new(l, psm);
	uint8_t b[4];

	c->ours = 1;
	put16(b, psm);
	put16(b + 2, c->lcid);
	c->id = sig(l, 0x02, 0, b, 4);
	return c;
}

static void
chan_free(struct chan *c)
{
	for (struct chan **q = &c->link->chans; *q; q = &(*q)->next)
		if (*q == c) {
			*q = c->next;
			break;
		}
	if (c->psm == PSM_AVDTP)
		av_closed(c);
	free(c);
}

void
chan_close(struct chan *c)
{
	uint8_t b[4];

	if (c->rcid != 0) {
		put16(b, c->rcid);
		put16(b + 2, c->lcid);
		sig(c->link, 0x06, 0, b, 4);
	}
	chan_free(c);
}

void
chan_send(struct chan *c, const void *p, size_t n)
{
	if (c->open && n <= c->mtu)
		send_cid(c->link, c->rcid, p, n);
}

static void
configure(struct chan *c)
{
	uint8_t b[8] = { 0 };

	put16(b, c->rcid);
	b[4] = 1;			/* option: our MTU */
	b[5] = 2;
	put16(b + 6, BR_MTU);
	sig(c->link, 0x04, 0, b, 8);
}

static void
chan_check(struct chan *c)
{
	if (c->open || !c->cfg_in || !c->cfg_out)
		return;
	c->open = 1;
	if (c->psm == PSM_AVDTP)
		av_opened(c);
}

static struct chan *
by_cid(struct link *l, unsigned lcid)
{
	struct chan *c;

	for (c = l->chans; c && c->lcid != lcid; c = c->next)
		;
	return c;
}

static void
sig_connect(struct link *l, uint8_t id, const uint8_t *p)
{
	unsigned psm = get16(p), result = 0, count = 0;
	uint8_t b[8] = { 0 };
	struct chan *c = NULL;

	for (struct chan *o = l->chans; o; o = o->next)
		count++;
	if (psm != PSM_SDP && !l->encrypted)
		result = 3;		/* security first */
	else if (count >= 8)
		result = 4;
	else if (psm != PSM_SDP && !(psm == PSM_AVDTP && av_accept(l,
	    (uint16_t)psm)))
		result = 2;		/* no such service */
	else {
		c = chan_new(l, (uint16_t)psm);
		c->rcid = get16(p + 2);
		put16(b, c->lcid);
	}
	put16(b + 2, get16(p + 2));
	put16(b + 4, result);
	sig(l, 0x03, id, b, 8);
	if (c != NULL)
		configure(c);
}

/* the other side's wishes; we only care how much it takes */
static void
sig_config(struct link *l, uint8_t id, const uint8_t *p, size_t n)
{
	struct chan *c = by_cid(l, get16(p));
	uint8_t b[6];
	int ok = 1;

	if (c == NULL || c->rcid == 0) {
		uint8_t r[6] = { 2 };	/* invalid channel */

		put16(r + 2, get16(p));
		sig(l, 0x01, id, r, 6);
		return;
	}
	for (size_t i = 4; i + 2 <= n && i + 2 + p[i + 1] <= n;
	    i += 2u + p[i + 1]) {
		if ((p[i] & 0x7f) == 1 && p[i + 1] == 2)
			c->mtu = get16(p + i + 2);
		else if (p[i] == 4 && p[i + 1] >= 1 && p[i + 2] != 0)
			ok = 0;		/* retransmission: never offered */
	}
	if (c->mtu < 48)
		c->mtu = 48;
	put16(b, c->rcid);
	put16(b + 2, get16(p + 2) & 1);
	put16(b + 4, ok ? 0 : 2);
	sig(l, 0x05, id, b, 6);
	if (ok && !(get16(p + 2) & 1)) {
		c->cfg_in = 1;
		chan_check(c);
	}
}

static void
sig_input(struct link *l, const uint8_t *p, size_t n)
{
	/* several commands may share a packet */
	while (n >= 4 && !l->dead) {
		uint8_t code = p[0], id = p[1], b[12] = { 0 };
		size_t len = get16(p + 2);
		const uint8_t *d = p + 4;
		struct chan *c;

		if (len > n - 4)
			return;
		switch (code) {
		case 0x01:		/* our request was not understood */
			for (c = l->chans; c; c = c->next)
				if (c->ours && c->id == id && !c->rcid) {
					chan_free(c);
					break;
				}
			break;
		case 0x02:
			if (len >= 4)
				sig_connect(l, id, d);
			break;
		case 0x03:
			if (len < 8 || (c = by_cid(l, get16(d + 2))) == NULL ||
			    !c->ours || c->rcid || get16(d + 4) == 1)
				break;	/* 1: wait */
			if (get16(d + 4) != 0 || get16(d) < 0x40) {
				blog("%s: no channel %u (%u)",
				    addr_str(&l->addr), c->psm, get16(d + 4));
				chan_free(c);
				break;
			}
			c->rcid = get16(d);
			configure(c);
			break;
		case 0x04:
			if (len >= 4)
				sig_config(l, id, d, len);
			break;
		case 0x05:
			if (len < 6 || (c = by_cid(l, get16(d))) == NULL)
				break;
			if (get16(d + 4) == 0) {
				c->cfg_out = 1;
				chan_check(c);
			} else if (get16(d + 4) != 4)	/* 4: pending */
				chan_close(c);
			break;
		case 0x06:
			if (len < 4)
				break;
			memcpy(b, d, 4);
			sig(l, 0x07, id, b, 4);
			if ((c = by_cid(l, get16(d))) != NULL &&
			    c->rcid == get16(d + 2))
				chan_free(c);
			break;
		case 0x08:		/* echo, without the data */
			sig(l, 0x09, id, NULL, 0);
			break;
		case 0x0a:
			if (len < 2)
				break;
			memcpy(b, d, 2);
			if (get16(d) == 2)	/* features: none */
				sig(l, 0x0b, id, b, 8);
			else if (get16(d) == 3) { /* fixed channels: one */
				b[4] = 2;
				sig(l, 0x0b, id, b, 12);
			} else {
				b[2] = 1;	/* not supported */
				sig(l, 0x0b, id, b, 4);
			}
			break;
		case 0x07: case 0x09: case 0x0b:
			break;
		default:
			sig(l, 0x01, id, b, 2);
		}
		p += 4 + len;
		n -= 4 + len;
	}
}

/* ---- service discovery: one record, "plays sound to you" ---- */

static const uint8_t record[] = {
	0x09, 0, 0, 0x0a, 0, 1, 0, 1,			/* handle */
	0x09, 0, 1, 0x35, 3, 0x19, 0x11, 0x0a,		/* audio source */
	0x09, 0, 4, 0x35, 16, 0x35, 6, 0x19, 1, 0, 0x09, 0, 25,
	    0x35, 6, 0x19, 0, 0x19, 0x09, 1, 3,		/* L2CAP 25, AVDTP 1.3 */
	0x09, 0, 5, 0x35, 3, 0x19, 0x10, 0x02,		/* public */
	0x09, 0, 9, 0x35, 8, 0x35, 6, 0x19, 0x11, 0x0d, 0x09, 1, 3,
	0x09, 3, 0x11, 0x09, 0, 1,			/* a player */
};

/* a sequence header: its content's length, and where it starts */
static int
seq(const uint8_t *p, size_t n, size_t *at, size_t *len)
{
	if (n >= 2 && p[0] == 0x35) {
		*at = 2;
		*len = p[1];
	} else if (n >= 3 && p[0] == 0x36) {
		*at = 3;
		*len = (size_t)p[1] << 8 | p[2];
	} else
		return -1;
	return *len <= n - *at ? 0 : -1;
}

/* are all services asked for ours? */
static int
sdp_match(const uint8_t *p, size_t n)
{
	static const uint8_t base[12] = { 0, 0, 0x10, 0, 0x80, 0, 0, 0x80,
	    0x5f, 0x9b, 0x34, 0xfb };
	int any = 0;

	while (n > 0) {
		unsigned u;
		size_t k;

		if (p[0] == 0x19 && n >= 3) {
			u = (unsigned)p[1] << 8 | p[2];
			k = 3;
		} else if ((p[0] == 0x1a && n >= 5) || (p[0] == 0x1c &&
		    n >= 17 && !memcmp(p + 5, base, 12))) {
			u = p[1] || p[2] ? 0 : (unsigned)p[3] << 8 | p[4];
			k = p[0] == 0x1a ? 5 : 17;
		} else
			return 0;
		if (u != 0x110a && u != 0x0100 && u != 0x0019 &&
		    u != 0x1002 && u != 0x110d)
			return 0;
		any = 1;
		p += k;
		n -= k;
	}
	return any;
}

/* the attributes in the list of numbers and ranges, as a sequence */
static size_t
sdp_attrs(const uint8_t *ask, size_t n, uint8_t *out)
{
	size_t len = 2;

	for (size_t i = 0; i < sizeof(record);) {
		unsigned id = (unsigned)record[i + 1] << 8 | record[i + 2];
		size_t v = i + 3, size;
		int want = 0;

		size = record[v] == 0x35 ? 2u + record[v + 1] :
		    record[v] == 0x0a ? 5 : 3;
		for (size_t k = 0; k < n;) {
			unsigned lo, hi;

			if (ask[k] == 0x09 && n - k >= 3) {
				lo = hi = (unsigned)ask[k + 1] << 8 |
				    ask[k + 2];
				k += 3;
			} else if (ask[k] == 0x0a && n - k >= 5) {
				lo = (unsigned)ask[k + 1] << 8 | ask[k + 2];
				hi = (unsigned)ask[k + 3] << 8 | ask[k + 4];
				k += 5;
			} else
				break;
			want |= id >= lo && id <= hi;
		}
		if (want) {
			memcpy(out + len, record + i, 3 + size);
			len += 3 + size;
		}
		i = v + size;
	}
	out[0] = 0x35;
	out[1] = (uint8_t)(len - 2);
	return len;
}

static void
sdp_input(struct chan *c, const uint8_t *p, size_t n)
{
	uint8_t r[160] = { 0 };
	size_t at, len, a2, l2, out = 0;

	if (n < 5)
		return;
	r[1] = p[1];
	r[2] = p[2];
	p += 5;
	n -= 5;
	switch (p[-5]) {
	case 0x02:			/* which records match? */
		if (seq(p, n, &at, &len) < 0)
			goto bad;
		r[0] = 0x03;
		if (sdp_match(p + at, len)) {
			r[6] = r[8] = 1;
			r[10] = r[12] = 1;
			out = 9;
		} else
			out = 5;
		break;
	case 0x04:			/* attributes of a record */
		if (n < 6 || seq(p + 6, n - 6, &at, &len) < 0)
			goto bad;
		if (memcmp(p, "\0\1\0\1", 4)) {
			r[6] = 2;	/* no such record */
			goto error;
		}
		r[0] = 0x05;
		out = sdp_attrs(p + 6 + at, len, r + 7);
		r[6] = (uint8_t)out;
		out += 3;
		break;
	case 0x06:			/* both in one */
		if (seq(p, n, &at, &len) < 0 || n < at + len + 2 ||
		    seq(p + at + len + 2, n - at - len - 2, &a2, &l2) < 0)
			goto bad;
		r[0] = 0x07;
		r[7] = 0x35;
		if (sdp_match(p + at, len))
			r[8] = (uint8_t)sdp_attrs(p + at + len + 2 + a2, l2,
			    r + 9);
		r[6] = (uint8_t)(2 + r[8]);
		out = 2u + r[6] + 1;
		break;
	default:
	bad:
		r[6] = 3;		/* syntax */
	error:
		r[0] = 0x01;
		out = 2;
	}
	r[4] = (uint8_t)out;
	chan_send(c, r, 5 + out);
}

/* ---- incoming packets ---- */

void
br_acl(uint16_t h, const uint8_t *p, size_t n)
{
	struct link *l = by_handle(h);
	struct chan *c;
	size_t want;

	if (l == NULL || l->dead)
		return;
	if ((h >> 12 & 3) != 1)
		l->rxlen = 0;
	else if (l->rxlen == 0)
		return;
	if (l->rxlen + n > sizeof(l->rx)) {
		l->rxlen = 0;
		return;
	}
	memcpy(l->rx + l->rxlen, p, n);
	l->rxlen += n;
	if (l->rxlen < 4 || l->rxlen < (want = 4u + get16(l->rx)))
		return;
	l->rxlen = 0;
	trace("<-", get16(l->rx + 2), l->rx + 4, want - 4);
	if (get16(l->rx + 2) == 1) {
		sig_input(l, l->rx + 4, want - 4);
		return;
	}
	if ((c = by_cid(l, get16(l->rx + 2))) == NULL || !c->open)
		return;
	if (c->psm == PSM_SDP)
		sdp_input(c, l->rx + 4, want - 4);
	else
		av_input(c, l->rx + 4, want - 4);
}
