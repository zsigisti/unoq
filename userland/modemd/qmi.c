/*
 * QMI, Qualcomm's messages: a 7-byte header (kind, transaction, number,
 * length) and fields, each with a type byte and a length.  MIT license.
 */
#include <string.h>
#include "modemd.h"

uint32_t
get(const uint8_t *p, int bytes)
{
	uint32_t v = 0;

	while (bytes-- > 0)
		v = v << 8 | p[bytes];
	return v;
}

static void
set(uint8_t *p, uint64_t v, int bytes)
{
	for (int i = 0; i < bytes; i++, v >>= 8)
		p[i] = (uint8_t)v;
}

void
msg_start(struct msg *m, int type, unsigned txn, unsigned id)
{
	m->b[0] = (uint8_t)type;
	set(m->b + 1, txn, 2);
	set(m->b + 3, id, 2);
	m->n = 7;
}

void
msg_add(struct msg *m, uint8_t t, const void *p, size_t n)
{
	if (n + 3 > sizeof(m->b) - m->n)
		return;
	m->b[m->n] = t;
	set(m->b + m->n + 1, n, 2);
	memcpy(m->b + m->n + 3, p, n);
	m->n += 3 + n;
}

void
msg_num(struct msg *m, uint8_t t, uint64_t v, int bytes)
{
	uint8_t b[8];

	set(b, v, bytes);
	msg_add(m, t, b, (size_t)bytes);
}

/* field 2 of every answer */
void
msg_result(struct msg *m, int error)
{
	uint8_t b[4] = { error ? 1 : 0, 0, (uint8_t)error, 0 };

	msg_add(m, 2, b, 4);
}

size_t
msg_end(struct msg *m)
{
	set(m->b + 5, m->n - 7, 2);
	return m->n;
}

/* the field of a type in a message; NULL: not there */
const uint8_t *
tlv(const uint8_t *p, size_t n, uint8_t t, size_t *len)
{
	for (size_t at = 7; at + 3 <= n; ) {
		size_t l = get(p + at + 1, 2);

		if (l > n - at - 3)
			break;
		if (p[at] == t) {
			*len = l;
			return p + at + 3;
		}
		at += 3 + l;
	}
	return NULL;
}
