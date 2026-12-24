/*
 * Copyright (c) 2023 Patrick Wildt <patrick@blueri.se>
 * Copyright (c) 2023 Mark Kettenis <kettenis@openbsd.org>
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

/*
 * RPM requests over GLINK (QCM2290).  The GLINK command handling is
 * OpenBSD's qcpas.c GLINK code; the transport differs: instead of two
 * SMEM FIFOs the RPM keeps both FIFOs in its message RAM, found through a
 * table of contents at the end of that RAM, and the channel is
 * "intentless" (data goes out without waiting for receive intents).
 * Everything is polled.  Attach runs alone; after it, rpm_lock (an
 * rwlock: a request polls up to 200 ms, too long to spin with interrupts
 * off) keeps one request on the FIFOs at a time.  Requests are rare.
 *
 * On top: SMD-RPM requests for PMIC regulators ("ldoa"/"smpa" resources
 * with swen/uv keys), used for supplies named in the device tree.
 */
#include <sys/systm.h>
#include <sys/malloc.h>
#include <sys/device.h>
#include <sys/rwlock.h>
#include <machine/cpufunc.h>
#include <machine/pmap.h>
#include <dev/ofw/fdt.h>
#include <dev/ofw/openfirm.h>
#include <dev/qcom/qcom.h>

#define RPM_TOC_SIZE		256
#define RPM_TOC_MAGIC		0x67727430	/* "grt0" */
#define RPM_TX_FIFO_ID		0x61703272	/* "ap2r" */
#define RPM_RX_FIFO_ID		0x72326170	/* "r2ap" */
#define APCS_IPC_OFF		8		/* qcm2290 apcs-hmss-global */

#define GLINK_CMD_VERSION		0
#define GLINK_CMD_VERSION_ACK		1
#define  GLINK_VERSION				1
#define  GLINK_FEATURE_INTENTLESS		(1 << 1)
#define GLINK_CMD_OPEN			2
#define GLINK_CMD_CLOSE			3
#define GLINK_CMD_OPEN_ACK		4
#define GLINK_CMD_INTENT		5
#define GLINK_CMD_RX_DONE		6
#define GLINK_CMD_RX_INTENT_REQ		7
#define GLINK_CMD_RX_INTENT_REQ_ACK	8
#define GLINK_CMD_TX_DATA		9
#define GLINK_CMD_CLOSE_ACK		11
#define GLINK_CMD_TX_DATA_CONT		12
#define GLINK_CMD_READ_NOTIF		13
#define GLINK_CMD_RX_DONE_W_REUSE	14

struct glink_msg {
	uint16_t cmd;
	uint16_t param1;
	uint32_t param2;
} __packed;

/* SMD-RPM */
#define RPM_SERVICE_TYPE_REQUEST	0x00716572	/* "req\0" */
#define RPM_MSG_TYPE_ERR		0x00727265	/* "err\0" */
#define RPM_MSG_TYPE_MSG_ID		0x2367736d	/* "msg#" */
#define RPM_RES_LDOA			0x616f646c	/* "ldoa" */
#define RPM_RES_SMPA			0x61706d73	/* "smpa" */
#define RPM_KEY_SWEN			0x6e657773	/* "swen" */
#define RPM_KEY_UV			0x00007675	/* "uv" */

struct rpm_pipe {
	vaddr_t		tail;		/* register: read index */
	vaddr_t		head;		/* register: write index */
	vaddr_t		fifo;
	uint32_t	len;
};

static struct {
	vaddr_t		ram;
	vaddr_t		ipc;
	struct rpm_pipe	tx, rx;
	uint32_t	lcid, rcid;
	int		open_ack, open_rx, version_ok;
	uint32_t	msg_id;
	int		reply;		/* 0 none, 1 ok, -1 error */
	uint32_t	reply_id;
	int		up;
} rpm;

static struct rwlock rpm_lock = RWLOCK_INITIALIZER("qcrpm");

static const char RPM_CHANNEL[] = "rpm_requests";
static const char SSR_CHANNEL[] = "glink_ssr";	/* "that processor is gone" */
#define SSR_LCID		2
static struct {
	uint32_t	rcid, seq;
	int		open_rx, opened;
	int		open_ack, done;
} ssr;

/* --- message RAM FIFOs, 32-bit accesses only --- */

static void
rx_peek(uint32_t off, void *buf, uint32_t n)
{
	uint8_t *b = buf;
	uint32_t t = mmio_read32(rpm.rx.tail) + off;

	while (n > 0) {
		if (t >= rpm.rx.len)
			t -= rpm.rx.len;
		uint32_t w = mmio_read32(rpm.rx.fifo + (t & ~3U));
		uint32_t k = MIN(4 - (t & 3), n);
		memcpy(b, (uint8_t *)&w + (t & 3), k);
		b += k;
		t += k;
		n -= k;
	}
}

static uint32_t
rx_avail(void)
{
	uint32_t h = mmio_read32(rpm.rx.head), t = mmio_read32(rpm.rx.tail);

	return h >= t ? h - t : rpm.rx.len - t + h;
}

static void
rx_advance(uint32_t n)
{
	uint32_t t = mmio_read32(rpm.rx.tail) + roundup(n, 8);

	if (t >= rpm.rx.len)
		t -= rpm.rx.len;
	mmio_write32(rpm.rx.tail, t);
}

/* one GLINK message: header + data, padded to 8 bytes, then the doorbell */
static int
tx_msg(const void *hdr, uint32_t hlen, const void *data, uint32_t dlen)
{
	uint8_t buf[128];
	uint32_t n = hlen + dlen, total = roundup(n, 8), h, t, room;

	if (total > sizeof(buf))
		return EMSGSIZE;
	memset(buf, 0, total);
	memcpy(buf, hdr, hlen);
	if (dlen)
		memcpy(buf + hlen, data, dlen);
	for (int i = 0; i < 1000; i++) {
		h = mmio_read32(rpm.tx.head);
		t = mmio_read32(rpm.tx.tail);
		room = t <= h ? rpm.tx.len - h + t : t - h;
		if (room > total)
			break;
		delay(100);
	}
	if (room <= total)
		return EBUSY;
	for (uint32_t i = 0; i < total; i += 4) {
		uint32_t w;

		memcpy(&w, buf + i, 4);
		mmio_write32(rpm.tx.fifo + h, w);
		h += 4;
		if (h >= rpm.tx.len)
			h -= rpm.tx.len;
	}
	__asm volatile("dsb sy" ::: "memory");
	mmio_write32(rpm.tx.head, h);
	__asm volatile("dsb sy" ::: "memory");
	mmio_write32(rpm.ipc, 1);
	return 0;
}

static void
send_cmd(uint16_t cmd, uint16_t p1, uint32_t p2)
{
	struct glink_msg m = { cmd, p1, p2 };

	tx_msg(&m, sizeof(m), NULL, 0);
}

/* --- GLINK receive (command handling from qcpas.c) --- */

static void
rpm_reply(const uint8_t *buf, uint32_t len)
{
	uint32_t w[5];

	/* header {service, length}, message {type, length, msg_id | text} */
	if (len < 20)
		return;
	memcpy(w, buf, sizeof(w));
	if (w[2] == RPM_MSG_TYPE_MSG_ID) {
		rpm.reply_id = w[4];
		if (rpm.reply == 0)
			rpm.reply = 1;
	} else if (w[2] == RPM_MSG_TYPE_ERR) {
		char err[48];
		uint32_t n = MIN(w[3], sizeof(err) - 1);

		n = MIN(n, len - 16);
		memcpy(err, buf + 16, n);
		err[n] = 0;
		printf("qcrpm: error reply: %s\n", err);
		rpm.reply = -1;
	}
}

/* Handle one message; returns 0 if nothing (complete) was waiting. */
static int
rx_one(void)
{
	struct glink_msg m;
	uint32_t avail = rx_avail();

	if (avail < sizeof(m))
		return 0;
	rx_peek(0, &m, sizeof(m));
	switch (m.cmd) {
	case GLINK_CMD_VERSION:
		/* remote-initiated negotiation: accept version 1 */
		rx_advance(sizeof(m));
		send_cmd(GLINK_CMD_VERSION_ACK, GLINK_VERSION,
		    m.param2 & GLINK_FEATURE_INTENTLESS);
		rpm.version_ok = 1;
		break;
	case GLINK_CMD_VERSION_ACK:
		rx_advance(sizeof(m));
		rpm.version_ok = 1;
		break;
	case GLINK_CMD_OPEN: {
		char name[32];
		uint32_t nl = m.param2;

		if (avail < sizeof(m) + nl)
			return 0;
		rx_peek(sizeof(m), name, MIN(nl, sizeof(name)));
		name[sizeof(name) - 1] = 0;
		rx_advance(sizeof(m) + nl);
		if (strcmp(name, RPM_CHANNEL) == 0) {
			rpm.rcid = m.param1;
			rpm.open_rx = 1;
		} else if (strcmp(name, SSR_CHANNEL) == 0) {
			ssr.rcid = m.param1;
			ssr.open_rx = 1;
		}
		send_cmd(GLINK_CMD_OPEN_ACK, m.param1, 0);
		break;
	}
	case GLINK_CMD_OPEN_ACK:
		rx_advance(sizeof(m));
		if (m.param1 == rpm.lcid)
			rpm.open_ack = 1;
		else if (m.param1 == SSR_LCID)
			ssr.open_ack = 1;
		break;
	case GLINK_CMD_CLOSE:
		rx_advance(sizeof(m));
		send_cmd(GLINK_CMD_CLOSE_ACK, m.param1, 0);
		if (m.param1 == rpm.rcid)
			rpm.open_rx = 0;
		break;
	case GLINK_CMD_INTENT:
		if (avail < sizeof(m) + 8 * m.param2)
			return 0;
		rx_advance(sizeof(m) + 8 * m.param2);
		break;
	case GLINK_CMD_TX_DATA:
	case GLINK_CMD_TX_DATA_CONT: {
		uint32_t sz[2];
		uint8_t buf[64];

		if (avail < sizeof(m) + 8)
			return 0;
		rx_peek(sizeof(m), sz, 8);
		if (avail < sizeof(m) + 8 + sz[0])
			return 0;
		rx_peek(sizeof(m) + 8, buf, MIN(sz[0], sizeof(buf)));
		rx_advance(sizeof(m) + 8 + sz[0]);
		if (m.param1 == rpm.rcid)
			rpm_reply(buf, MIN(sz[0], sizeof(buf)));
		else if (ssr.open_rx && m.param1 == ssr.rcid && sz[0] >= 12) {
			uint32_t w[3];	/* version, 1: done, number */

			memcpy(w, buf, sizeof(w));
			if (w[0] == 0 && w[1] == 1 && w[2] == ssr.seq)
				ssr.done = 1;
		}
		break;
	}
	case GLINK_CMD_READ_NOTIF:
		rx_advance(sizeof(m));
		mmio_write32(rpm.ipc, 1);
		break;
	case GLINK_CMD_CLOSE_ACK:
	case GLINK_CMD_RX_DONE:
	case GLINK_CMD_RX_DONE_W_REUSE:
	case GLINK_CMD_RX_INTENT_REQ:
	case GLINK_CMD_RX_INTENT_REQ_ACK:
		rx_advance(sizeof(m));
		break;
	default:
		/* no way to know its length: drop everything queued */
		printf("qcrpm: unknown command %u, dropping %u bytes\n",
		    m.cmd, avail);
		mmio_write32(rpm.rx.tail, mmio_read32(rpm.rx.head));
		return 0;
	}
	return 1;
}

/* Poll until *flag becomes nonzero or about `ms` milliseconds pass. */
static int
poll_for(volatile int *flag, int ms)
{
	for (int i = 0; i < ms * 10; i++) {
		while (rx_one())
			;
		if (*flag)
			return 0;
		delay(100);
	}
	return ETIMEDOUT;
}

/* --- SMD-RPM requests --- */

int
qcrpm_write(uint32_t type, uint32_t id, const uint32_t *kv, int nkv)
{
	struct {
		struct glink_msg m;
		uint32_t chunk, left;
	} __packed h;
	uint32_t req[7 + 3 * 4];
	int err;

	if (!rpm.up || nkv > 4)
		return ENXIO;
	rw_enter_write(&rpm_lock);
	req[0] = RPM_SERVICE_TYPE_REQUEST;
	req[1] = 20 + 12 * nkv;
	req[2] = ++rpm.msg_id;
	req[3] = 0;			/* active set */
	req[4] = type;
	req[5] = id;
	req[6] = 12 * nkv;
	for (int i = 0; i < nkv; i++) {
		req[7 + 3 * i] = kv[2 * i];
		req[8 + 3 * i] = 4;
		req[9 + 3 * i] = kv[2 * i + 1];
	}
	h.m.cmd = GLINK_CMD_TX_DATA;
	h.m.param1 = rpm.lcid;
	h.m.param2 = 0;			/* intentless */
	h.chunk = 28 + 12 * nkv;
	h.left = 0;
	rpm.reply = 0;
	err = tx_msg(&h, sizeof(h), req, h.chunk);
	if (err == 0 && (err = poll_for(&rpm.reply, 200)) == 0 &&
	    rpm.reply < 0)
		err = EIO;
	rw_exit_write(&rpm_lock);
	return err;
}

/*
 * Tell the RPM that another processor has stopped: it has a link to it, too,
 * and must forget it before that processor starts again.  The message is
 * that of Linux's qcom_glink_ssr.c.
 */
int
qcrpm_gone(const char *who)
{
	struct {
		struct glink_msg m;
		uint32_t chunk, left;
	} __packed h = { { GLINK_CMD_TX_DATA, SSR_LCID, 0 }, 0, 0 };
	struct {
		uint32_t version, command, seq, len;
		char name[32];
	} b = { 0 };
	int err = 0;

	if (!rpm.up)
		return ENXIO;
	rw_enter_write(&rpm_lock);
	if (!ssr.opened) {
		struct glink_msg m = { GLINK_CMD_OPEN, SSR_LCID,
		    sizeof(SSR_CHANNEL) };

		if ((err = tx_msg(&m, sizeof(m), SSR_CHANNEL,
		    sizeof(SSR_CHANNEL))) == 0)
			err = poll_for(&ssr.open_ack, 200);
		if (err == 0)
			err = poll_for(&ssr.open_rx, 200);
		ssr.opened = err == 0;
	}
	if (err == 0) {
		b.seq = ++ssr.seq;
		b.len = strlen(who);
		strlcpy(b.name, who, sizeof(b.name));
		h.chunk = sizeof(b);
		ssr.done = 0;
		if ((err = tx_msg(&h, sizeof(h), &b, sizeof(b))) == 0)
			err = poll_for(&ssr.done, 1000);
	}
	rw_exit_write(&rpm_lock);
	if (err)
		printf("qcrpm: it doesn't know that %s is gone (%d)\n", who,
		    err);
	return err;
}

/*
 * Turn on the supply `name` ("vddrf" for vddrf-supply) of device node
 * `node`: a pm2250-style RPM regulator node named lN or sN, set to its
 * regulator-min-microvolt.
 */
int
qcrpm_supply_enable(int node, const char *name)
{
	char prop[40], *rn;
	uint32_t type, id, uv, kv[4];
	int r, n = 0, err;

	snprintf(prop, sizeof(prop), "%s-supply", name);
	r = OF_getnodebyphandle(OF_getpropint(node, prop, 0));
	if (r <= 0)
		return ENOENT;
	rn = fdt_node_name(fdt_node(r));
	if (rn == NULL || (rn[0] != 'l' && rn[0] != 's'))
		return ENOENT;
	type = rn[0] == 'l' ? RPM_RES_LDOA : RPM_RES_SMPA;
	id = (uint32_t)strtol(rn + 1, NULL, 10);
	uv = OF_getpropint(r, "regulator-min-microvolt", 0);
	if (uv) {
		kv[n++] = RPM_KEY_UV;
		kv[n++] = uv;
	}
	kv[n++] = RPM_KEY_SWEN;
	kv[n++] = 1;
	err = qcrpm_write(type, id, kv, n / 2);
	printf("qcrpm: %s (%s, %u uV) %s\n", name, rn, uv,
	    err ? "failed" : "on");
	return err;
}

/* --- attach: glink-edge node of the RPM --- */

static int
qcrpm_attach(struct device *self, struct fdt_attach_args *fa)
{
	int node = fa->fa_node, ram, mb;
	uint32_t ph[2], toc[RPM_TOC_SIZE / 4];
	struct fdt_reg reg, mreg;

	/* opt-in until proven on the board */
	if (!cmdline_get("qcrpm"))
		return -1;
	ram = OF_getnodebyphandle(OF_getpropint(node, "qcom,rpm-msg-ram", 0));
	if (ram <= 0 || fdt_get_reg(fdt_node(ram), 0, &reg))
		return -1;
	if (OF_getpropintarray(node, "mboxes", ph, sizeof(ph)) < 4 ||
	    (mb = OF_getnodebyphandle(ph[0])) <= 0 ||
	    fdt_get_reg(fdt_node(mb), 0, &mreg))
		return -1;
	rpm.ram = pmap_mapdev(reg.addr, reg.size);
	rpm.ipc = pmap_mapdev(mreg.addr, mreg.size) + APCS_IPC_OFF;
	for (int i = 0; i < RPM_TOC_SIZE / 4; i++)
		toc[i] = mmio_read32(rpm.ram + reg.size - RPM_TOC_SIZE + 4 * i);
	if (toc[0] != RPM_TOC_MAGIC || toc[1] > (RPM_TOC_SIZE - 8) / 12) {
		printf("qcrpm: no table of contents in message RAM\n");
		return -1;
	}
	for (uint32_t i = 0; i < toc[1]; i++) {
		uint32_t id = toc[2 + 3 * i], off = toc[3 + 3 * i],
		    size = toc[4 + 3 * i];
		struct rpm_pipe *p = id == RPM_TX_FIFO_ID ? &rpm.tx :
		    id == RPM_RX_FIFO_ID ? &rpm.rx : NULL;

		if (p == NULL || off + size > reg.size)
			continue;
		p->tail = rpm.ram + off;
		p->head = rpm.ram + off + 4;
		p->fifo = rpm.ram + off + 8;
		p->len = size;
	}
	if (rpm.tx.len == 0 || rpm.rx.len == 0) {
		printf("qcrpm: FIFOs missing from the table of contents\n");
		return -1;
	}
	printf("qcrpm0 at %#llx: RPM GLINK, fifos tx %u rx %u, rx pending %u\n",
	    (unsigned long long)reg.addr, rpm.tx.len, rpm.rx.len, rx_avail());

	send_cmd(GLINK_CMD_VERSION, GLINK_VERSION, GLINK_FEATURE_INTENTLESS);
	if (poll_for(&rpm.version_ok, 500)) {
		printf("qcrpm: no version reply\n");
		return -1;
	}
	rpm.lcid = 1;
	{
		struct glink_msg m = { GLINK_CMD_OPEN, (uint16_t)rpm.lcid,
		    sizeof(RPM_CHANNEL) };

		tx_msg(&m, sizeof(m), RPM_CHANNEL, sizeof(RPM_CHANNEL));
	}
	if (poll_for(&rpm.open_ack, 500) || poll_for(&rpm.open_rx, 500)) {
		printf("qcrpm: %s did not open (ack %d, remote %d)\n",
		    RPM_CHANNEL, rpm.open_ack, rpm.open_rx);
		return -1;
	}
	rpm.up = 1;
	printf("qcrpm0: %s open\n", RPM_CHANNEL);
	return 0;
}

static const char *const qcrpm_compat[] = { "qcom,glink-rpm", NULL };
static const struct cfdriver qcrpm_cd = {
	"qcrpm", qcrpm_compat, sizeof(struct device), qcrpm_attach,
	0, 1, CD_DEFER | CD_QUIET
};
DRIVER(qcrpm_cd);
