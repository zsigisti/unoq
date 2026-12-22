/*
 * btd: HID report descriptors (HID 1.11) and the reports they describe.
 * Only input matters: keyboards, media keys, mice.  No I/O here, so that it
 * can be tested on its own.  MIT license, see LICENSE.
 */
#include <string.h>
#include "btd.h"

#define PAGE_DESKTOP	0x01
#define PAGE_KEYBOARD	0x07
#define PAGE_BUTTON	0x09
#define PAGE_CONSUMER	0x0c

struct globals {
	uint16_t page;
	int32_t	 lmin;
	uint32_t size, count;
	uint8_t	 id;
};

static uint32_t
item_u(const uint8_t *p, int n)
{
	return n == 0 ? 0 : n == 1 ? p[0] : n == 2 ? get16(p) : get32(p);
}

static int32_t
item_s(const uint8_t *p, int n)
{
	return n == 0 ? 0 : n == 1 ? (int8_t)p[0] :
	    n == 2 ? (int16_t)get16(p) : (int32_t)get32(p);
}

/* the number of fields we can use, or -1 for a broken descriptor */
int
hid_parse(struct hid_map *m, const uint8_t *p, size_t n)
{
	struct globals g = { 0 }, stack[4];
	struct hid_field l = { 0 };		/* the local items */
	uint32_t pos[256] = { 0 };		/* bits so far, per id */
	int sp = 0, ranged = 0;

	memset(m, 0, sizeof(*m));
	for (size_t i = 0; i < n;) {
		uint8_t tag = p[i] & 0xfc;
		int len = p[i] & 3;

		if (p[i] == 0xfe) {		/* long item: skip */
			if (i + 2 >= n)
				return -1;
			i += 3u + p[i + 1];
			continue;
		}
		if (len == 3)
			len = 4;
		if (n - i - 1 < (size_t)len)
			return -1;
		const uint8_t *d = p + i + 1;
		uint32_t u = item_u(d, len);

		i += 1u + (size_t)len;
		switch (tag) {
		case 0x04: g.page = (uint16_t)u; break;
		case 0x14: g.lmin = item_s(d, len); break;
		case 0x74: g.size = u; break;
		case 0x94: g.count = u; break;
		case 0x84:
			g.id = (uint8_t)u;
			m->ids = 1;
			break;
		case 0xa4:
			if (sp == 4)
				return -1;
			stack[sp++] = g;
			break;
		case 0xb4:
			if (sp == 0)
				return -1;
			g = stack[--sp];
			break;
		case 0x08:
			if (len == 4)
				l.page = (uint16_t)(u >> 16);
			if (l.nusage < 24)
				l.usage[l.nusage++] = (uint16_t)u;
			break;
		case 0x18:
			if (len == 4)
				l.page = (uint16_t)(u >> 16);
			l.umin = (uint16_t)u;
			ranged = 1;
			break;
		case 0x28:
			l.umax = (uint16_t)u;
			break;
		case 0x80:				/* Input */
			if (g.size > 32 || g.count > 4096 ||
			    pos[g.id] + g.size * g.count > 8 * 512)
				return -1;
			if (l.page == 0)
				l.page = g.page;
			if (!(u & 1) && g.size && g.count && m->nf < 48 &&
			    (l.nusage || ranged) &&
			    (l.page == PAGE_KEYBOARD || l.page == PAGE_BUTTON ||
			    l.page == PAGE_DESKTOP ||
			    l.page == PAGE_CONSUMER)) {
				struct hid_field *f = &m->f[m->nf];

				*f = l;
				f->id = g.id;
				f->size = (uint8_t)g.size;
				f->count = (uint16_t)g.count;
				f->bit = (uint16_t)pos[g.id];
				f->array = !(u & 2);
				f->rel = (u & 4) != 0;
				f->sign = g.lmin < 0;
				f->lmin = g.lmin;
				if (ranged)
					f->nusage = 0;
				if (l.page == PAGE_KEYBOARD) {
					int k;

					for (k = 0; k < m->nf; k++)
						if (m->f[k].page == l.page &&
						    m->f[k].id == g.id)
							break;
					if (k < m->nf)
						f->slot = m->f[k].slot;
					else if (m->nslot < HID_SLOTS)
						f->slot = (uint8_t)m->nslot++;
					else
						goto skip;
				}
				m->nf++;
			}
skip:
			pos[g.id] += g.size * g.count;
			/* FALLTHROUGH */
		case 0x90: case 0xb0: case 0xa0: case 0xc0:
			memset(&l, 0, sizeof(l));	/* locals end here */
			ranged = 0;
			break;
		}
	}
	return m->nf;
}

static uint32_t
bits(const uint8_t *p, size_t n, uint32_t at, int size)
{
	uint32_t v = 0;

	for (int i = 0; i < size; i++, at++)
		if (at / 8 < n && p[at / 8] >> (at & 7) & 1)
			v |= 1u << i;
	return v;
}

static int32_t
value(const struct hid_field *f, const uint8_t *p, size_t n, int i)
{
	uint32_t v = bits(p, n, f->bit + (uint32_t)i * f->size, f->size);

	if (f->sign && f->size < 32 && (v >> (f->size - 1) & 1))
		v |= ~0u << f->size;
	return (int32_t)v;
}

/* the usage of a field's k-th control (variable) or of value k (array) */
static int
usage(const struct hid_field *f, int k)
{
	if (k < 0)
		return 0;
	if (f->nusage)			/* the last one repeats */
		return f->array && k >= f->nusage ? 0 :
		    f->usage[k < f->nusage ? k : f->nusage - 1];
	k += f->umin;
	return k <= f->umax ? k : 0;
}

/* tell about every key whose state in any report changed */
static void
key_changes(struct hid_map *m, const struct hid_out *o, void *arg)
{
	for (int b = 0; b < 32; b++) {
		uint8_t now = 0, diff;

		for (int s = 0; s < m->nslot; s++)
			now |= m->keys[s][b];
		diff = now ^ m->down[b];
		m->down[b] = now;
		for (int k = 0; diff; k++, diff >>= 1)
			if (diff & 1)
				o->key(arg, b * 8 + k, now >> k & 1);
	}
}

void
hid_input(struct hid_map *m, uint8_t id, const uint8_t *p, size_t n,
    const struct hid_out *o, void *arg)
{
	uint8_t keys[32] = { 0 }, buttons = 0;
	uint16_t cons[4] = { 0 };
	int slot = -1, ncons = 0, has_btn = 0, has_cons = 0, bad = 0;
	int x = 0, y = 0, wheel = 0, pan = 0;

	for (int k = 0; k < m->nf; k++) {
		const struct hid_field *f = &m->f[k];

		/* a missing tail means nothing pressed only if some came */
		if (f->id != id || f->bit / 8 >= n)
			continue;
		if (f->page == PAGE_KEYBOARD)
			slot = f->slot;
		else if (f->page == PAGE_BUTTON)
			has_btn = 1;
		else if (f->page == PAGE_CONSUMER && !f->rel)
			has_cons = 1;
		for (int i = 0; i < f->count; i++) {
			int32_t v = value(f, p, n, i);
			int u = f->array ? (v ? usage(f, v - f->lmin) : 0) :
			    usage(f, i);

			if (u == 0 || (!f->array && v == 0))
				continue;
			switch (f->page) {
			case PAGE_KEYBOARD:
				if (u == 1)	/* too many keys at once */
					bad = 1;
				if (u > 3 && u < 256)
					keys[u / 8] |= (uint8_t)(1 << (u & 7));
				break;
			case PAGE_BUTTON:
				if (u <= 8)
					buttons |= (uint8_t)(1 << (u - 1));
				break;
			case PAGE_CONSUMER:
				if (f->rel) {
					if (u == 0x238)
						pan += v;
				} else if (ncons < 4)
					cons[ncons++] = (uint16_t)u;
				break;
			case PAGE_DESKTOP:
				if (!f->rel)
					break;
				if (u == 0x30)
					x += v;
				else if (u == 0x31)
					y += v;
				else if (u == 0x38)
					wheel += v;
				break;
			}
		}
	}
	if (slot >= 0 && !bad) {
		memcpy(m->keys[slot], keys, 32);
		key_changes(m, o, arg);
	}
	if (has_btn) {
		uint8_t diff = buttons ^ m->buttons;

		m->buttons = buttons;
		for (int k = 0; diff; k++, diff >>= 1)
			if (diff & 1)
				o->button(arg, k + 1, buttons >> k & 1);
	}
	if (has_cons) {
		uint16_t was[4];

		memcpy(was, m->cons, sizeof(was));
		memcpy(m->cons, cons, sizeof(cons));
		for (int i = 0; i < 4; i++) {
			int j;

			for (j = 0; j < 4 && was[i] != cons[j]; j++)
				;
			if (was[i] && j == 4)
				o->consumer(arg, was[i], 0);
		}
		for (int i = 0; i < 4; i++) {
			int j;

			for (j = 0; j < 4 && cons[i] != was[j]; j++)
				;
			if (cons[i] && j == 4)
				o->consumer(arg, cons[i], 1);
		}
	}
	if (x || y || wheel || pan)
		o->motion(arg, x, y, wheel, pan);
}

/* the device is gone: nothing stays held */
void
hid_release(struct hid_map *m, const struct hid_out *o, void *arg)
{
	memset(m->keys, 0, sizeof(m->keys));
	key_changes(m, o, arg);
	for (int k = 0; k < 8; k++)
		if (m->buttons >> k & 1)
			o->button(arg, k + 1, 0);
	m->buttons = 0;
	for (int i = 0; i < 4; i++)
		if (m->cons[i])
			o->consumer(arg, m->cons[i], 0);
	memset(m->cons, 0, sizeof(m->cons));
}
