/*
 * btd: what the radio does (scan, connect), the links, and L2CAP's fixed
 * channels.  MIT license, see LICENSE.
 */
#include <stdlib.h>
#include <string.h>
#include "br.h"

struct conn *conns;

/* ---- the radio ---- */

/*
 * One thing at a time: scanning when a person asked, else connecting, either
 * to the one device being paired or to any paired keyboard or mouse that is
 * away.  le_update() moves towards that, one HCI command after the other,
 * and is called again whenever something ended.
 */
static int want_scan, scanning;
static int have_target;			/* le_connect() */
static uint8_t target_type;
static bdaddr_t target;
static enum { IDLE, CONNECTING, CANCELLING } init;
static int init_target, init_stale;	/* what the pending connect is for */

static int
bonds_away(void)
{
	int n = 0;

	for (struct bond *b = bonds; b; b = b->next) {
		struct conn *c;

		for (c = conns; c && c->bond != b; c = c->next)
			;
		if (b->hid && !b->stale && c == NULL)
			n++;
	}
	return n;
}

static void
update_later(void *arg)
{
	(void)arg;
	le_update();
}

static void
create_done(int status, const uint8_t *p, size_t n, void *arg)
{
	(void)p, (void)n, (void)arg;
	if (status) {
		blog("cannot connect (%#x)", status);
		init = IDLE;
		timer_set(update_later, NULL, 2000);
	}
}

static void
cancel_done(int status, const uint8_t *p, size_t n, void *arg)
{
	(void)p, (void)n, (void)arg;
	/* the end is a connection complete event; refused: there was nothing
	 * to cancel, and the event for that is on its way or was here */
	if (status && init == CANCELLING) {
		init = IDLE;
		le_update();
	}
}

/*
 * Being found: always while someone waits for a new device ("btctl accept"),
 * and as long as a phone or computer is paired, so that it can come back.
 * One such connection at a time.
 */
static int accepting, advertising;

static void
advertise(int on)
{
	/* 30 to 50 ms, connectable, public address, all channels */
	static const uint8_t par[15] = { 48, 0, 80, 0, 0, 0, 0, 0, 0, 0, 0,
	    0, 0, 7, 0 };
	/* findable, LE only; then our name; the answer has the terminal */
	static const uint8_t data[32] = { 9, 2, 1, 6, 5, 9, 'u', 'n', 'o',
	    'q' };
	static const uint8_t scan[32] = { 18, 17, 7, 0x9e, 0xca, 0xdc, 0x24,
	    0x0e, 0xe5, 0xa9, 0xe0, 0x93, 0xf3, 0xa3, 0xb5, 1, 0, 0x40, 0x6e };
	uint8_t b = (uint8_t)on;

	if (on == advertising)
		return;
	if (on) {
		hci_post(HCI_OP(8, 0x06), par, 15, NULL, NULL);
		hci_post(HCI_OP(8, 0x08), data, 32, NULL, NULL);
		hci_post(HCI_OP(8, 0x09), scan, 32, NULL, NULL);
	}
	hci_post(HCI_OP(8, 0x0a), &b, 1, NULL, NULL);
	advertising = on;
}

static int
want_adverts(void)
{
	int want = accepting;

	for (struct conn *c = conns; c; c = c->next)
		if (!c->central)
			return 0;
	for (struct bond *b = bonds; b; b = b->next)
		want |= !b->hid && b->mitm;
	return want;
}

void
le_accept(int on)
{
	accepting = on;
	le_update();
}

/* tell the chip about paired devices' keys, to see through their changing
 * addresses, and which of them to connect to */
static void
load_lists(void)
{
	uint8_t b[39];
	int irks = 0;

	advertise(0);			/* it refuses changes meanwhile */

	hci_post(HCI_OP(8, 0x2d), "\0", 1, NULL, NULL);
	hci_post(HCI_OP(8, 0x29), NULL, 0, NULL, NULL);
	hci_post(HCI_OP(8, 0x10), NULL, 0, NULL, NULL);
	for (struct bond *bo = bonds; bo; bo = bo->next) {
		struct conn *c;

		for (c = conns; c && c->bond != bo; c = c->next)
			;
		if (!bo->hid || bo->stale || c != NULL)
			continue;
		b[0] = bo->type;
		memcpy(b + 1, bo->addr.b, 6);
		hci_post(HCI_OP(8, 0x11), b, 7, NULL, NULL);
		if (bo->have_irk) {
			memcpy(b + 7, bo->irk, 16);
			memset(b + 23, 0, 16);
			hci_post(HCI_OP(8, 0x27), b, 39, NULL, NULL);
			/* device privacy: also take the identity address */
			b[7] = 1;
			hci_post(HCI_OP(8, 0x4e), b, 8, NULL, NULL);
			irks++;
		}
	}
	if (irks)
		hci_post(HCI_OP(8, 0x2d), "\1", 1, NULL, NULL);
}

void
le_update(void)
{
	int want = !want_scan && (have_target || bonds_away() > 0);

	if (init == CANCELLING)
		return;
	if (init == CONNECTING) {
		if (want && init_target == have_target && !init_stale) {
			advertise(want_adverts());
			return;
		}
		init = CANCELLING;
		hci_post(HCI_OP(8, 0x0e), NULL, 0, cancel_done, NULL);
		return;
	}
	if (scanning != want_scan) {
		/* active; 30 of every 100 ms: listening all the time leaves
		 * the search for classic devices (br.c) without the radio */
		static const uint8_t par[7] = { 1, 0xa0, 0, 0x30, 0, 0, 0 };
		uint8_t on[2] = { (uint8_t)want_scan, 0 };

		if (want_scan)
			hci_post(HCI_OP(8, 0x0b), par, 7, NULL, NULL);
		hci_post(HCI_OP(8, 0x0c), on, 2, NULL, NULL);
		scanning = want_scan;
	}
	if (want) {
		uint8_t b[25] = { 0 };

		if (!have_target)
			load_lists();
		put16(b, 0x60);			/* look every 60 ms */
		put16(b + 2, have_target ? 0x60 : 0x30);
		b[4] = !have_target;		/* the accept list */
		if (have_target) {
			b[5] = target_type;
			memcpy(b + 6, target.b, 6);
		}
		put16(b + 13, 12);		/* 15 to 30 ms */
		put16(b + 15, 24);
		put16(b + 19, 400);		/* lost after 4 s */
		hci_post(HCI_OP(8, 0x0d), b, 25, create_done, NULL);
		init = CONNECTING;
		init_target = have_target;
		init_stale = 0;
	}
	advertise(want_adverts());
}

void
le_scan(int on)
{
	want_scan = on;
	le_update();
}

int
le_connect(uint8_t type, const bdaddr_t *a)
{
	if (have_target)
		return -1;
	have_target = 1;
	target_type = type & 1;
	target = *a;
	init_stale = 1;
	le_update();
	return 0;
}

void
le_connect_stop(void)
{
	have_target = 0;
	le_update();
}

/* the set of devices to wait for changed */
void
le_bonds_changed(void)
{
	init_stale = 1;
	le_update();
}

/* ---- links ---- */

static struct conn *
conn_get(unsigned handle)
{
	struct conn *c;

	for (c = conns; c && c->handle != (handle & 0xfff); c = c->next)
		;
	return c;
}

struct conn *
conn_by_addr(uint8_t type, const bdaddr_t *a)
{
	struct bond *b = bond_find(type, a);

	for (struct conn *c = conns; c; c = c->next)
		if ((b && c->bond == b) ||
		    (c->type == (type & 1) && !memcmp(&c->addr, a, 6)))
			return c;
	return NULL;
}

const char *
conn_name(struct conn *c)
{
	return c->bond && c->bond->name[0] ? c->bond->name :
	    addr_str(&c->addr);
}

void
conn_close(struct conn *c, uint8_t why)
{
	uint8_t b[3];

	if (c->dead)
		return;
	c->dead = 1;
	put16(b, c->handle);
	b[2] = why;
	hci_post(HCI_OP(1, 6), b, 3, NULL, NULL);
}

void
conn_encrypt(struct conn *c, const uint8_t ltk[16], uint16_t ediv,
    const uint8_t rnd[8])
{
	uint8_t b[28];

	put16(b, c->handle);
	memcpy(b + 2, rnd, 8);
	put16(b + 10, ediv);
	memcpy(b + 12, ltk, 16);
	hci_post(HCI_OP(8, 0x19), b, 28, NULL, NULL);
	explicit_bzero(b, sizeof(b));
}

static void
connected(const uint8_t *p, size_t n, int enhanced)
{
	/* status, handle, role, peer type and address [, our RPA, its RPA] */
	uint8_t st = p[0];
	struct conn *c;
	int was = init;

	if (n < (enhanced ? 29u : 17u))
		return;
	if (st != 0 || p[3] == 0) {
		init = IDLE;
		if (st == 0 && have_target && init_target)
			have_target = 0;
	}
	if (st != 0) {
		if (was == CONNECTING)
			blog("connecting failed (%#x)", st);
		le_update();
		return;
	}
	if (conn_get(get16(p + 1)) != NULL)
		return;
	if ((c = calloc(1, sizeof(*c))) == NULL)
		btd_restart("out of memory");
	c->handle = get16(p + 1) & 0xfff;
	c->central = p[3] == 0;
	c->type = p[4] & 1;
	memcpy(c->addr.b, p + 5, 6);
	c->bond = bond_find(c->type, &c->addr);
	if (enhanced && (p[4] & 2) && memcmp(p + 17, "\0\0\0\0\0\0", 6)) {
		c->type = 1;		/* it used a changing address */
		memcpy(c->addr.b, p + 17, 6);
	}
	c->own = hci_addr;
	c->mtu = 23;
	c->next = conns;
	conns = c;
	bdbg("connected to %s, handle %u, as %s", addr_str(&c->addr),
	    c->handle, c->central ? "central" : "peripheral");
	if (!c->central)
		advertising = 0;	/* a connection ends it */
	att_start(c);
	if (!c->central) {
		/* every 15 ms, and lost after 4 s; Linux starts out with
		 * less than half a second, which one bad moment exceeds.
		 * Longer packets and the fast radio mode are the central's
		 * to ask for: when both did, the link often died. */
		static const uint8_t ask[12] = { 0x12, 1, 8, 0, 12, 0, 12, 0,
		    0, 0, 0x90, 1 };

		l2cap_send(c, CID_SIG, ask, 12);
	}
	ctl_connected(c);
	if (c->central && c->bond && c->bond->have_ltk && !c->smp)
		conn_encrypt(c, c->bond->ltk, c->bond->ediv, c->bond->rand);
	le_update();
}

static unsigned slots_used;

static void acl_flush(void);

static void
disconnected(const uint8_t *p, size_t n)
{
	struct conn *c;

	if (n < 4 || p[0] != 0 || (c = conn_get(get16(p + 1))) == NULL)
		return;
	bdbg("%s disconnected (%#x)", addr_str(&c->addr), p[3]);
	c->dead = 1;
	for (struct conn **q = &conns; *q; q = &(*q)->next)
		if (*q == c) {
			*q = c->next;
			break;
		}
	slots_used -= c->inflight;
	term_close(c);
	hog_free(c);
	smp_free(c);
	att_free(c);
	ctl_closed(c, p[3]);
	free(c);
	acl_flush();
	le_update();
}

static void
encrypted(const uint8_t *p, size_t n, int refresh)
{
	struct conn *c;
	int ok;

	if (n < (refresh ? 3u : 4u) || (c = conn_get(get16(p + 1))) == NULL)
		return;
	ok = p[0] == 0 && (refresh || p[3]);
	if (!ok) {
		if (p[0] == 0x06 && c->bond) {
			c->bond->stale = 1;
			blog("%s no longer knows us: forget it and pair again",
			    conn_name(c));
		} else
			blog("%s: encryption failed (%#x)", conn_name(c), p[0]);
	}
	c->encrypted = (uint8_t)ok;
	c->mitm = ok && !c->smp && c->bond && c->bond->mitm;
	if (c->smp)
		smp_encrypted(c, ok);
	else if (!ok)
		conn_close(c, 0x05);
	else if (c->central)
		hog_start(c);
}

/* ---- L2CAP ---- */

struct frag {
	struct frag *next;
	uint16_t handle;
	size_t	 n;
	uint8_t	 b[];
};
static struct frag *fragq, **fragtail = &fragq;

static void
acl_flush(void)
{
	while (fragq != NULL) {
		struct frag *f = fragq;
		struct conn *c = conn_get(f->handle);

		if (c != NULL && slots_used >= hci_acl_slots)
			return;
		if ((fragq = f->next) == NULL)
			fragtail = &fragq;
		if (c != NULL) {
			slots_used++;
			c->inflight++;
			c->queued--;
			if (h4_send(H4_ACL, f->b, f->n) < 0)
				btd_restart("cannot send to the chip");
		}
		free(f);
	}
}

void
l2cap_send(struct conn *c, uint16_t cid, const void *data, size_t n)
{
	uint8_t pkt[4 + LE_MTU + 8];
	size_t max = hci_acl_mtu;

	if (c->dead || n > sizeof(pkt) - 4)
		return;
	if (max > 1024)
		max = 1024;
	put16(pkt, (unsigned)n);
	put16(pkt + 2, cid);
	memcpy(pkt + 4, data, n);
	n += 4;
	for (size_t at = 0; at < n; at += max) {
		size_t k = n - at < max ? n - at : max;
		struct frag *f = malloc(sizeof(*f) + 4 + k);

		if (f == NULL)
			btd_restart("out of memory");
		f->next = NULL;
		f->handle = c->handle;
		f->n = 4 + k;
		put16(f->b, c->handle | (at ? 1u << 12 : 0));
		put16(f->b + 2, (unsigned)k);
		memcpy(f->b + 4, pkt + at, k);
		c->queued++;
		*fragtail = f;
		fragtail = &f->next;
	}
	acl_flush();
}

static void
sent(const uint8_t *p, size_t n)
{
	for (size_t i = 0; n >= 1 && i < p[0] && 1 + 4 * (i + 1) <= n; i++) {
		struct conn *c = conn_get(get16(p + 1 + 4 * i));
		unsigned k = get16(p + 3 + 4 * i);

		if (c == NULL) {
			br_sent(get16(p + 1 + 4 * i) & 0xfff, k);
			continue;
		}
		if (k > c->inflight)
			k = c->inflight;
		c->inflight -= k;
		slots_used -= k;
	}
	acl_flush();
	for (struct conn *c = conns; c; c = c->next)
		if (c->term && c->queued == 0)
			term_room(c);
}

/* LE signalling: the peripheral asks for other connection timing */
static void
sig_input(struct conn *c, const uint8_t *p, size_t n)
{
	uint8_t r[6], b[14] = { 0 };

	if (n < 4)
		return;
	r[1] = p[1];
	if (p[0] != 0x12) {
		if (p[0] & 1 && p[0] != 0x01) {	/* a response to nothing */
			return;
		}
		r[0] = 0x01;			/* not understood */
		put16(r + 2, 2);
		put16(r + 4, 0);
		if (p[0] != 0x01)
			l2cap_send(c, CID_SIG, r, 6);
		return;
	}
	if (n < 12)
		return;
	unsigned lo = get16(p + 4), hi = get16(p + 6), lat = get16(p + 8),
	    to = get16(p + 10);
	int ok = c->central && lo >= 6 && lo <= hi && hi <= 3200 &&
	    lat <= 499 && to >= 10 && to <= 3200 && to * 4 > (1 + lat) * hi;
	r[0] = 0x13;
	put16(r + 2, 2);
	put16(r + 4, !ok);
	l2cap_send(c, CID_SIG, r, 6);
	if (ok) {
		put16(b, c->handle);
		memcpy(b + 2, p + 4, 8);
		hci_post(HCI_OP(8, 0x13), b, 14, NULL, NULL);
	}
}

void
conn_acl(uint16_t h, const uint8_t *p, size_t n)
{
	struct conn *c = conn_get(h);

	if (c == NULL)
		br_acl(h, p, n);
	if (c == NULL || c->dead)
		return;
	if ((h >> 12 & 3) != 1) {		/* a new packet */
		c->rxlen = 0;
		c->rxwant = 0;
	} else if (c->rxlen == 0)
		return;				/* the rest of a dropped one */
	if (c->rxlen + n > sizeof(c->rx)) {
		bdbg("%s: packet too long, dropped", addr_str(&c->addr));
		c->rxlen = 0;
		return;
	}
	memcpy(c->rx + c->rxlen, p, n);
	c->rxlen += n;
	if (c->rxlen < 4)
		return;
	c->rxwant = 4u + get16(c->rx);
	if (c->rxlen < c->rxwant)
		return;
	n = c->rxwant - 4;
	c->rxlen = 0;
	switch (get16(c->rx + 2)) {
	case CID_ATT: att_input(c, c->rx + 4, n); break;
	case CID_SMP: smp_input(c, c->rx + 4, n); break;
	case CID_SIG: sig_input(c, c->rx + 4, n); break;
	}
}

/* ---- events ---- */

static void
param_request(const uint8_t *p, size_t n)
{
	uint8_t b[14] = { 0 };

	if (n < 10)
		return;
	memcpy(b, p, 10);
	hci_post(HCI_OP(8, 0x20), b, 14, NULL, NULL);
}

static void
adverts(const uint8_t *p, size_t n)
{
	const uint8_t *q = p + 1, *end = p + n;

	if (n < 1)
		return;
	for (int i = 0; i < p[0] && end - q >= 10; i++) {
		size_t len = q[8];
		bdaddr_t a;

		if ((size_t)(end - q) < 10 + len)
			return;
		memcpy(a.b, q + 2, 6);
		ctl_advert(q[1] & 1, &a, q + 9, len, (int8_t)q[9 + len]);
		q += 10 + len;
	}
}

void
conn_event(uint8_t code, const uint8_t *p, size_t n)
{
	struct conn *c;

	if (br_event(code, p, n))
		return;
	switch (code) {
	case 0x05: disconnected(p, n); break;
	case 0x08: encrypted(p, n, 0); break;
	case 0x30: encrypted(p, n, 1); break;
	case 0x13: sent(p, n); break;
	case EVT_LE_META:
		if (n < 2)
			break;
		switch (p[0]) {
		case 0x01: connected(p + 1, n - 1, 0); break;
		case 0x0a: connected(p + 1, n - 1, 1); break;
		case 0x02: adverts(p + 1, n - 1); break;
		case 0x05:
			if (n >= 13 && (c = conn_get(get16(p + 1))) != NULL)
				smp_ltk_request(c, p + 3, get16(p + 11));
			break;
		case 0x06: param_request(p + 1, n - 1); break;
		}
		break;
	}
}
