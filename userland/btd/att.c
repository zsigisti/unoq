/*
 * btd: the attribute protocol, as a client (one request at a time, the rest
 * queued) and as a small server.  MIT license, see LICENSE.
 */
#include <stdlib.h>
#include <string.h>
#include "btd.h"

struct req {
	struct req *next;
	att_cb	 cb;
	void	*arg;
	size_t	 n;
	uint8_t	 b[];
};
struct att_client {
	struct req *q, **tail, *now;
};

static void
att_timeout(void *arg)
{
	struct conn *c = arg;

	blog("%s: no answer for 30 s", conn_name(c));
	conn_close(c, 0x13);
}

static void
next_req(struct conn *c)
{
	struct att_client *a = c->att;

	if (a->now != NULL || a->q == NULL || c->dead)
		return;
	a->now = a->q;
	if ((a->q = a->q->next) == NULL)
		a->tail = &a->q;
	timer_set(att_timeout, c, 30000);
	l2cap_send(c, CID_ATT, a->now->b, a->now->n);
}

void
att_req(struct conn *c, const uint8_t *p, size_t n, att_cb cb, void *arg)
{
	struct req *r = malloc(sizeof(*r) + n);

	if (r == NULL)
		btd_restart("out of memory");
	r->next = NULL;
	r->cb = cb;
	r->arg = arg;
	r->n = n;
	memcpy(r->b, p, n);
	*c->att->tail = r;
	c->att->tail = &r->next;
	next_req(c);
}

void
att_cmd(struct conn *c, const uint8_t *p, size_t n)
{
	l2cap_send(c, CID_ATT, p, n);
}

static void
mtu_done(struct conn *c, int err, const uint8_t *p, size_t n, void *arg)
{
	(void)arg;
	if (err == 0 && n >= 3) {
		unsigned m = get16(p + 1);

		if (m > c->mtu)
			c->mtu = m < LE_MTU ? m : LE_MTU;
		bdbg("%s: MTU %u", addr_str(&c->addr), c->mtu);
	}
}

void
att_start(struct conn *c)
{
	uint8_t b[3] = { 0x02 };

	if ((c->att = calloc(1, sizeof(*c->att))) == NULL)
		btd_restart("out of memory");
	c->att->tail = &c->att->q;
	put16(b + 1, LE_MTU);
	if (c->central)
		att_req(c, b, 3, mtu_done, NULL);
}

void
att_free(struct conn *c)
{
	struct att_client *a = c->att;
	struct req *r;

	timer_del(att_timeout, c);
	if (a == NULL)
		return;
	if ((r = a->now) != NULL) {
		a->now = NULL;
		if (r->cb)
			r->cb(c, -1, NULL, 0, r->arg);
		free(r);
	}
	while ((r = a->q) != NULL) {
		a->q = r->next;
		if (r->cb)
			r->cb(c, -1, NULL, 0, r->arg);
		free(r);
	}
	free(a);
	c->att = NULL;
}

/* ---- server: who we are, nothing else yet ---- */

static const struct attr {
	uint16_t type;
	const char *val;
	uint8_t	 len;
	uint16_t end;			/* services: last handle */
} db[] = {
	[1] = { 0x2800, "\x00\x18", 2, 5 },		/* Generic Access */
	[2] = { 0x2803, "\x02\x03\x00\x00\x2a", 5, 0 },
	[3] = { 0x2a00, "unoq", 4, 0 },			/* name */
	[4] = { 0x2803, "\x02\x05\x00\x01\x2a", 5, 0 },
	[5] = { 0x2a01, "\x80\x00", 2, 0 },		/* a computer */
	[6] = { 0x2800, "\x01\x18", 2, 6 },		/* Generic Attribute */
};
#define NDB	((unsigned)(sizeof(db) / sizeof(db[0])))

static void
att_error(struct conn *c, uint8_t op, unsigned h, uint8_t code)
{
	uint8_t r[5] = { 0x01, op };

	put16(r + 2, h);
	r[4] = code;
	l2cap_send(c, CID_ATT, r, 5);
}

static void
serve(struct conn *c, const uint8_t *p, size_t n)
{
	uint8_t r[LE_MTU], op = p[0];
	unsigned lo, hi, h, t;
	size_t len, each = 0;

	switch (op) {
	case 0x02:				/* MTU */
		if (n != 3)
			break;
		r[0] = 0x03;
		put16(r + 1, LE_MTU);
		l2cap_send(c, CID_ATT, r, 3);
		if ((t = get16(p + 1)) > c->mtu)
			c->mtu = t < LE_MTU ? t : LE_MTU;
		return;
	case 0x04:				/* find information */
		if (n != 5)
			break;
		lo = get16(p + 1);
		hi = get16(p + 3);
		if (lo == 0 || lo > hi) {
			att_error(c, op, lo, 0x01);
			return;
		}
		r[0] = 0x05;
		r[1] = 1;
		len = 2;
		for (h = lo; h < NDB && h <= hi && len + 4 <= c->mtu; h++) {
			put16(r + len, h);
			put16(r + len + 2, db[h].type);
			len += 4;
		}
		if (len == 2)
			att_error(c, op, lo, 0x0a);
		else
			l2cap_send(c, CID_ATT, r, len);
		return;
	case 0x06:				/* find by type value */
		if (n < 7)
			break;
		lo = get16(p + 1);
		hi = get16(p + 3);
		r[0] = 0x07;
		len = 1;
		for (h = lo ? lo : 1; h < NDB && h <= hi && len + 4 <= c->mtu;
		    h++)
			if (get16(p + 5) == 0x2800 && db[h].type == 0x2800 &&
			    db[h].len == n - 7 &&
			    !memcmp(db[h].val, p + 7, n - 7)) {
				put16(r + len, h);
				put16(r + len + 2, db[h].end);
				len += 4;
			}
		if (len == 1)
			att_error(c, op, lo, 0x0a);
		else
			l2cap_send(c, CID_ATT, r, len);
		return;
	case 0x08:				/* read by type */
	case 0x10:				/* read by group type */
		if (n != 7 && n != 21)
			break;
		lo = get16(p + 1);
		hi = get16(p + 3);
		if (lo == 0 || lo > hi) {
			att_error(c, op, lo, 0x01);
			return;
		}
		t = n == 7 ? get16(p + 5) : 0;
		if (op == 0x10 && t != 0x2800) {
			att_error(c, op, lo, 0x10);
			return;
		}
		r[0] = (uint8_t)(op + 1);
		len = 2;
		for (h = lo; h < NDB && h <= hi; h++) {
			size_t k = (op == 0x10 ? 4u : 2u) + db[h].len;

			if (db[h].type != t)
				continue;
			if ((each && k != each) || len + k > c->mtu)
				break;
			each = k;
			put16(r + len, h);
			if (op == 0x10)
				put16(r + len + 2, db[h].end);
			memcpy(r + len + k - db[h].len, db[h].val, db[h].len);
			len += k;
		}
		r[1] = (uint8_t)each;
		if (len == 2)
			att_error(c, op, lo, 0x0a);
		else
			l2cap_send(c, CID_ATT, r, len);
		return;
	case 0x0a:				/* read */
	case 0x0c:				/* read from an offset */
		if (n != (op == 0x0a ? 3u : 5u))
			break;
		h = get16(p + 1);
		lo = op == 0x0c ? get16(p + 3) : 0;
		if (h == 0 || h >= NDB)
			att_error(c, op, h, 0x01);
		else if (lo > db[h].len)
			att_error(c, op, h, 0x07);
		else {
			r[0] = (uint8_t)(op + 1);
			len = db[h].len - lo;
			if (len > c->mtu - 1)
				len = c->mtu - 1;
			memcpy(r + 1, db[h].val + lo, len);
			l2cap_send(c, CID_ATT, r, 1 + len);
		}
		return;
	case 0x12:				/* write */
		if (n < 3)
			break;
		h = get16(p + 1);
		att_error(c, op, h, h == 0 || h >= NDB ? 0x01 : 0x03);
		return;
	default:
		if (!(op & 0x40))		/* commands get no answer */
			att_error(c, op, 0, 0x06);
		return;
	}
	att_error(c, op, 0, 0x04);
}

void
att_input(struct conn *c, const uint8_t *p, size_t n)
{
	struct att_client *a = c->att;
	struct req *r;

	if (n < 1 || a == NULL)
		return;
	switch (p[0]) {
	case 0x1b:				/* notification */
	case 0x1d:				/* indication */
		if (n >= 3)
			hog_notify(c, get16(p + 1), p + 3, n - 3);
		if (p[0] == 0x1d)
			l2cap_send(c, CID_ATT, "\x1e", 1);
		return;
	case 0x1e:
		return;
	case 0x01: case 0x03: case 0x05: case 0x07: case 0x09: case 0x0b:
	case 0x0d: case 0x0f: case 0x11: case 0x13: case 0x17: case 0x19:
		if ((r = a->now) == NULL)
			return;
		if (p[0] == 0x01 ? n < 5 || p[1] != r->b[0] :
		    p[0] != r->b[0] + 1)
			return;			/* not the answer to this */
		timer_del(att_timeout, c);
		a->now = NULL;
		if (r->cb)
			r->cb(c, p[0] == 0x01 ? (p[4] ? p[4] : 0x0e) : 0, p, n,
			    r->arg);
		free(r);
		if (c->att)
			next_req(c);
		return;
	}
	serve(c, p, n);
}
