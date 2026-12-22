/*
 * btd: HID over GATT.  Finds a device's HID services, reads what its reports
 * mean, switches them on and turns them into events.  What was found is kept
 * for the next connection, so a waking keyboard works at once.
 * MIT license, see LICENSE.
 */
#include <stdlib.h>
#include <string.h>
#include "btd.h"

#define U_BATTERY	0x180f
#define U_HID		0x1812
#define NSVC		4
#define NCHR		48

struct chr {
	uint8_t	 svc, props;
	uint8_t	 id, kind;		/* report id; 1 input, 2 out, 3 feature */
	uint16_t uuid, val, ccc, ref;
};
struct svc {
	uint16_t uuid, lo, hi;
	struct hid_map map;
};
struct hog {
	struct svc svc[NSVC];
	struct chr chr[NCHR];
	int	 nsvc, nchr;
	int	 at;			/* service or characteristic in work */
	int	 ready, battery;
	uint8_t	 desc[1024];		/* report descriptor being read */
	size_t	 desclen;
	char	 name[40];
};

static void find_services(struct conn *, unsigned);
static void find_chars(struct conn *, unsigned);
static void find_descs(struct conn *, unsigned);
static void read_map(struct conn *);
static void read_refs(struct conn *);
static void subscribe(struct conn *);

/* ---- events ---- */

static void
on_key(void *c, int usage, int down)
{
	ctl_input_event("key %s %d %d", conn_name(c), usage, down);
}

static void
on_consumer(void *c, int usage, int down)
{
	ctl_input_event("media %s %d %d", conn_name(c), usage, down);
}

static void
on_button(void *c, int n, int down)
{
	ctl_input_event("button %s %d %d", conn_name(c), n, down);
}

static void
on_motion(void *c, int x, int y, int wheel, int pan)
{
	ctl_input_event("move %s %d %d %d %d", conn_name(c), x, y, wheel, pan);
}

static const struct hid_out out =
    { on_key, on_consumer, on_button, on_motion };

void
hog_notify(struct conn *c, uint16_t h, const uint8_t *p, size_t n)
{
	struct hog *g = c->hog;

	if (g == NULL || !g->ready || !c->encrypted)
		return;
	for (int i = 0; i < g->nchr; i++) {
		struct chr *r = &g->chr[i];

		if (r->val != h)
			continue;
		if (r->uuid == 0x2a19 && n >= 1)
			g->battery = p[0];
		else if (r->uuid == 0x2a4d)
			hid_input(&g->svc[r->svc].map, r->id, p, n, &out, c);
		return;
	}
}

int
hog_battery(struct conn *c)
{
	return c->hog && c->hog->ready ? c->hog->battery : -1;
}

/* ---- discovery, one step after the other ---- */

static void
not_found(struct conn *c, const char *why)
{
	bdbg("%s: %s", conn_name(c), why);
	free(c->hog);
	c->hog = NULL;
}

static void
range_req(struct conn *c, uint8_t op, unsigned lo, unsigned hi, int type,
    att_cb cb)
{
	uint8_t b[7] = { op };

	put16(b + 1, lo);
	put16(b + 3, hi);
	if (type >= 0)
		put16(b + 5, (unsigned)type);
	att_req(c, b, type >= 0 ? 7 : 5, cb, NULL);
}

static void
name_done(struct conn *c, int err, const uint8_t *p, size_t n, void *arg)
{
	struct hog *g = c->hog;

	(void)arg;
	if (err < 0 || g == NULL)
		return;
	if (err == 0 && n > 4) {
		size_t k = n - 4;

		if (k > sizeof(g->name) - 1)
			k = sizeof(g->name) - 1;
		for (size_t i = 0; i < k; i++)	/* it goes into text files */
			g->name[i] = p[4 + i] < ' ' || p[4 + i] == 0x7f ? '?' :
			    (char)p[4 + i];
		if (c->bond && strcmp(c->bond->name, g->name)) {
			strlcpy(c->bond->name, g->name, sizeof(c->bond->name));
			store_save();
		}
	}
	find_services(c, 1);
}

static void
services_done(struct conn *c, int err, const uint8_t *p, size_t n, void *arg)
{
	struct hog *g = c->hog;
	unsigned hi = 0xffff;

	(void)arg;
	if (err < 0 || g == NULL)
		return;
	if (err == 0 && n >= 2 && p[1] >= 6) {
		for (size_t i = 2; i + p[1] <= n; i += p[1]) {
			unsigned u = p[1] == 6 ? get16(p + i + 4) : 0;

			hi = get16(p + i + 2);
			if ((u == U_HID || u == U_BATTERY) && g->nsvc < NSVC) {
				g->svc[g->nsvc].uuid = (uint16_t)u;
				g->svc[g->nsvc].lo = get16(p + i);
				g->svc[g->nsvc++].hi = (uint16_t)hi;
			}
		}
		if (hi != 0xffff) {
			find_services(c, hi + 1);
			return;
		}
	}
	int hid = 0;
	for (int i = 0; i < g->nsvc; i++)
		hid += g->svc[i].uuid == U_HID;
	if (c->bond && c->bond->hid != (hid > 0)) {
		c->bond->hid = hid > 0;
		store_save();
	}
	if (!hid) {
		not_found(c, "not a keyboard or mouse");
		return;
	}
	g->at = 0;
	find_chars(c, g->svc[0].lo);
}

static void
find_services(struct conn *c, unsigned from)
{
	range_req(c, 0x10, from, 0xffff, 0x2800, services_done);
}

static void
chars_done(struct conn *c, int err, const uint8_t *p, size_t n, void *arg)
{
	struct hog *g = c->hog;
	unsigned last = 0;

	(void)arg;
	if (err < 0 || g == NULL)
		return;
	if (err == 0 && n >= 2 && p[1] >= 7) {
		for (size_t i = 2; i + p[1] <= n; i += p[1]) {
			struct chr *r = &g->chr[g->nchr];

			last = get16(p + i);
			if (p[1] != 7 || g->nchr == NCHR)
				continue;
			r->svc = (uint8_t)g->at;
			r->props = p[i + 2];
			r->val = get16(p + i + 3);
			r->uuid = get16(p + i + 5);
			g->nchr++;
		}
		if (last >= g->svc[g->at].lo && last < g->svc[g->at].hi) {
			g->svc[g->at].lo = (uint16_t)(last + 1);
			find_chars(c, last + 1);
			return;
		}
	}
	if (++g->at < g->nsvc)
		find_chars(c, g->svc[g->at].lo);
	else {
		g->at = 0;
		find_descs(c, g->nchr ? g->chr[0].val + 1u : 0);
	}
}

static void
find_chars(struct conn *c, unsigned from)
{
	range_req(c, 0x08, from, c->hog->svc[c->hog->at].hi, 0x2803,
	    chars_done);
}

/* the last handle that can belong to a characteristic */
static unsigned
chr_end(struct hog *g, int i)
{
	return i + 1 < g->nchr && g->chr[i + 1].svc == g->chr[i].svc ?
	    g->chr[i + 1].val - 2u : g->svc[g->chr[i].svc].hi;
}

static void
descs_done(struct conn *c, int err, const uint8_t *p, size_t n, void *arg)
{
	struct hog *g = c->hog;
	unsigned h = 0;

	(void)arg;
	if (err < 0 || g == NULL)
		return;
	if (err == 0 && n >= 2 && p[1] == 1)
		for (size_t i = 2; i + 4 <= n; i += 4) {
			unsigned u = get16(p + i + 2);

			h = get16(p + i);
			if (u == 0x2902)
				g->chr[g->at].ccc = (uint16_t)h;
			else if (u == 0x2908)
				g->chr[g->at].ref = (uint16_t)h;
		}
	if (h > g->chr[g->at].val && h < chr_end(g, g->at)) {
		find_descs(c, h + 1);
		return;
	}
	g->at++;
	find_descs(c, g->at < g->nchr ? g->chr[g->at].val + 1u : 0);
}

static void
find_descs(struct conn *c, unsigned from)
{
	struct hog *g = c->hog;

	for (; g->at < g->nchr; from = ++g->at < g->nchr ?
	    g->chr[g->at].val + 1u : 0) {
		struct chr *r = &g->chr[g->at];

		if ((r->uuid == 0x2a4d || r->uuid == 0x2a19) &&
		    from <= chr_end(g, g->at)) {
			range_req(c, 0x04, from, chr_end(g, g->at), -1,
			    descs_done);
			return;
		}
	}
	g->at = -1;
	g->desclen = 0;
	read_map(c);
}

static void
map_done(struct conn *c, int err, const uint8_t *p, size_t n, void *arg)
{
	struct hog *g = c->hog;
	size_t k = n ? n - 1 : 0;

	(void)arg;
	if (err < 0 || g == NULL)
		return;
	if (err == 0 && k > 0 && k <= sizeof(g->desc) - g->desclen) {
		memcpy(g->desc + g->desclen, p + 1, k);
		g->desclen += k;
		if (k == c->mtu - 1) {		/* full: there may be more */
			uint8_t b[5] = { 0x0c };

			put16(b + 1, g->chr[g->at].val);
			put16(b + 3, (unsigned)g->desclen);
			att_req(c, b, 5, map_done, NULL);
			return;
		}
	}
	bdump("report map", g->desc, g->desclen);
	k = (size_t)hid_parse(&g->svc[g->chr[g->at].svc].map, g->desc,
	    g->desclen);
	bdbg("%s: report map %zu bytes, %d input fields", conn_name(c),
	    g->desclen, (int)k);
	g->desclen = 0;
	read_map(c);
}

static void
read_map(struct conn *c)
{
	struct hog *g = c->hog;
	uint8_t b[3] = { 0x0a };

	while (++g->at < g->nchr)
		if (g->chr[g->at].uuid == 0x2a4b) {
			put16(b + 1, g->chr[g->at].val);
			att_req(c, b, 3, map_done, NULL);
			return;
		}
	g->at = -1;
	read_refs(c);
}

static void
ref_done(struct conn *c, int err, const uint8_t *p, size_t n, void *arg)
{
	struct hog *g = c->hog;

	(void)arg;
	if (err < 0 || g == NULL)
		return;
	if (err == 0 && n >= 3) {
		g->chr[g->at].id = p[1];
		g->chr[g->at].kind = p[2];
	}
	read_refs(c);
}

static void
read_refs(struct conn *c)
{
	struct hog *g = c->hog;
	uint8_t b[3] = { 0x0a };

	while (++g->at < g->nchr) {
		struct chr *r = &g->chr[g->at];

		if (r->uuid == 0x2a4d && r->ref) {
			put16(b + 1, r->ref);
			att_req(c, b, 3, ref_done, NULL);
			return;
		}
	}
	subscribe(c);
}

static void
battery_done(struct conn *c, int err, const uint8_t *p, size_t n, void *arg)
{
	(void)arg;
	if (err == 0 && n >= 2 && c->hog)
		c->hog->battery = p[1];
}

static void
subscribed(struct conn *c, int err, const uint8_t *p, size_t n, void *arg)
{
	(void)p, (void)n, (void)arg;
	if (err <= 0 || c->hog == NULL)
		return;
	/* the device changed since we looked: look again */
	bdbg("%s: switching a report on failed (%#x)", conn_name(c), err);
}

static void
subscribe(struct conn *c)
{
	struct hog *g = c->hog;
	int on = 0;

	for (int i = 0; i < g->nchr; i++) {
		struct chr *r = &g->chr[i];
		uint8_t b[5] = { 0x12 };

		if (r->uuid == 0x2a19) {
			b[0] = 0x0a;
			put16(b + 1, r->val);
			att_req(c, b, 3, battery_done, NULL);
			b[0] = 0x12;
		} else if (r->uuid != 0x2a4d || r->kind > 1)
			continue;
		if (!(r->props & 0x10) || r->ccc == 0)
			continue;
		put16(b + 1, r->ccc);
		b[3] = 1;
		b[4] = 0;
		att_req(c, b, 5, subscribed, NULL);
		on += r->uuid == 0x2a4d;
	}
	g->ready = 1;
	ctl_event("input %s ready, %d report%s", conn_name(c), on,
	    on == 1 ? "" : "s");
}

/* the link is encrypted: is this a keyboard or a mouse? */
void
hog_start(struct conn *c)
{
	if (c->hog != NULL || c->bond == NULL)
		return;
	if (c->bond->cache != NULL) {
		c->hog = c->bond->cache;
		c->bond->cache = NULL;
		subscribe(c);
		return;
	}
	if ((c->hog = calloc(1, sizeof(*c->hog))) == NULL)
		btd_restart("out of memory");
	c->hog->battery = -1;
	range_req(c, 0x08, 1, 0xffff, 0x2a00, name_done);
}

void
hog_free(struct conn *c)
{
	struct hog *g = c->hog;

	if (g == NULL)
		return;
	for (int i = 0; i < g->nsvc; i++)
		hid_release(&g->svc[i].map, &out, c);
	c->hog = NULL;
	if (g->ready && c->bond && c->bond->cache == NULL)
		c->bond->cache = g;
	else
		free(g);
}

void
hog_drop(struct bond *b)
{
	free(b->cache);
	b->cache = NULL;
}
