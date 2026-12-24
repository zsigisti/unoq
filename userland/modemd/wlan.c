/*
 * The Wi-Fi firmware's own service, WLFW: it wants to know where its
 * memory is and gets the calibration data for this board, then it starts.
 * MIT license.  Message numbers and order as in Linux's ath10k (ISC
 * license).
 */
#include <sys/stat.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "modemd.h"

#define MSA_ADDR	0x51900000u	/* the device tree's wlan_msa */
#define MSA_SIZE	0x100000u
#define BOARD		"bus=snoc,qmi-board-id=ff,qmi-chip-id=%x,variant=ArduinoImola"
#define SEGMENT		6144u

enum { W_IND_REGISTER = 0x20, W_FW_READY, W_MODE, W_CFG, W_CAP, W_BDF,
	W_CAL_REPORT, W_MSA_READY_IND = 0x2b, W_MSA_INFO = 0x2d, W_MSA_READY,
	W_HOST_CAP = 0x34 };

static struct from server;
static enum { S_NONE, S_ARRIVED, S_WAIT_MSA, S_MSA, S_WAIT_FW, S_READY,
	S_FAILED } state;
static unsigned txn;
static int answered, msa_ready, fw_ready;
static uint8_t reply[8192];
static size_t reply_len;
static uint32_t chip_id = 0xff;

void
wlfw_server(struct from s)
{
	mlog("the Wi-Fi firmware is there (%u:%u)", s.node, s.port);
	server = s;
	state = S_ARRIVED;
}

void
wlfw_input(const uint8_t *p, size_t n)
{
	if (p[0] == QMI_IND) {
		if (QMI_ID(p) == W_MSA_READY_IND)
			msa_ready = 1;
		else if (QMI_ID(p) == W_FW_READY)
			fw_ready = 1;
		else
			mlog("wlfw: message %#x", QMI_ID(p));
		return;
	}
	if (p[0] != QMI_RESP || QMI_TXN(p) != txn || n > sizeof(reply))
		return;
	memcpy(reply, p, n);
	reply_len = n;
	answered = 1;
}

/* ask and wait; the error number in the answer, -1: none came */
static int
ask(struct msg *m, const char *what)
{
	const uint8_t *r;
	size_t n;
	int64_t end = now_ms() + 10000;
	int e;

	answered = 0;
	qrtr_send(PORT_WLFW, server, m->b, msg_end(m));
	while (!answered) {
		if (now_ms() > end) {
			mlog("wlfw: %s: no answer", what);
			return -1;
		}
		pump(100);
	}
	r = tlv(reply, reply_len, 2, &n);
	e = r == NULL || n < 4 ? -1 : get(r, 2) ? (int)get(r + 2, 2) : 0;
	if (e || verbose)
		mlog("wlfw: %s: %d", what, e);
	return e;
}

static void
begin(struct msg *m, unsigned id)
{
	if (++txn > 0xffff)
		txn = 1;
	msg_start(m, QMI_REQ, txn, id);
}

/* this board's piece of board-2.bin: records in records */
static uint8_t *
board_data(size_t *len)
{
	char path[256], want[128];
	uint8_t *b = NULL, *out = NULL;
	struct stat st;
	size_t n, at = 20;
	int fd;

	snprintf(want, sizeof(want), BOARD, chip_id);
	snprintf(path, sizeof(path), "%s/board-2.bin", fwdir);
	if ((fd = open(path, O_RDONLY)) < 0 || fstat(fd, &st) < 0 ||
	    (b = malloc(n = (size_t)st.st_size)) == NULL ||
	    read(fd, b, n) != (ssize_t)n || n < 20 ||
	    memcmp(b, "QCA-ATH10K-BOARD", 17)) {
		mlog("%s: %s", path, errno ? strerror(errno) : "wrong file");
		goto out;
	}
	while (at + 8 <= n && out == NULL) {
		size_t l = get(b + at + 4, 4), in = at + 8, end;
		int match = 0;

		if (l > n - in)
			break;
		end = in + l;
		while (get(b + at, 4) == 0 && in + 8 <= end) {
			uint32_t id = get(b + in, 4);
			size_t k = get(b + in + 4, 4);

			if (k > end - in - 8)
				break;
			if (id == 0)
				match |= k == strlen(want) &&
				    memcmp(b + in + 8, want, k) == 0;
			else if (id == 1 && match && (out = malloc(k))) {
				memcpy(out, b + in + 8, k);
				*len = k;
				break;
			}
			in += 8 + ((k + 3) & ~(size_t)3);
		}
		at = at + 8 + ((l + 3) & ~(size_t)3);
	}
	if (out == NULL)
		mlog("%s: nothing for %s", path, want);
out:
	if (fd >= 0)
		close(fd);
	free(b);
	return out;
}

static int
arrive(void)
{
	struct msg m;
	const uint8_t *p;
	size_t n;

	begin(&m, W_IND_REGISTER);
	msg_num(&m, 0x10, 1, 1);		/* tell us: ready */
	msg_num(&m, 0x13, 1, 1);		/* and its memory, too */
	msg_num(&m, 0x15, 0x4b4e454c, 4);
	if (ask(&m, "register"))
		return -1;
	if ((p = tlv(reply, reply_len, 0x10, &n)) && n == 8 && (get(p, 4) & 2))
		fw_ready = 1;
	if (fw_ready)
		return 0;
	begin(&m, W_HOST_CAP);
	msg_num(&m, 0x10, 0, 4);
	if (ask(&m, "host capabilities") < 0)	/* some don't know it */
		return -1;
	begin(&m, W_MSA_INFO);
	msg_num(&m, 1, MSA_ADDR, 8);
	msg_num(&m, 2, MSA_SIZE, 4);
	if (ask(&m, "memory"))
		return -1;
	if ((p = tlv(reply, reply_len, 3, &n)) && n > 0)
		for (int i = 0; i < p[0] && 1u + 13u * (i + 1u) <= n; i++)
			if (verbose)
				mlog("wlfw: region %#x, %#x bytes, secure %u",
				    get(p + 1 + 13 * i, 4),
				    get(p + 9 + 13 * i, 4), p[13 + 13 * i]);
	usleep(20000);
	begin(&m, W_MSA_READY);
	if (ask(&m, "memory ready"))
		return -1;
	begin(&m, W_CAP);
	if (ask(&m, "capabilities"))
		return -1;
	if ((p = tlv(reply, reply_len, 0x10, &n)) && n >= 8)
		chip_id = get(p, 4);
	p = tlv(reply, reply_len, 0x14, &n);
	mlog("Wi-Fi firmware %.*s, chip %#x", p ? (int)n : 0,
	    p ? (const char *)p : "", chip_id);
	return 0;
}

static int
calibrate(void)
{
	size_t len = 0, at = 0;
	uint8_t *b = board_data(&len), data[2 + SEGMENT];
	struct msg m;
	int e;

	if (b == NULL)
		return -1;
	for (uint32_t seg = 0; at < len; seg++) {
		size_t k = len - at < SEGMENT ? len - at : SEGMENT;

		begin(&m, W_BDF);
		msg_num(&m, 1, 1, 1);
		msg_num(&m, 0x10, 0, 4);
		msg_num(&m, 0x11, len, 4);
		msg_num(&m, 0x12, seg, 4);
		data[0] = (uint8_t)k;
		data[1] = (uint8_t)(k >> 8);
		memcpy(data + 2, b + at, k);
		msg_add(&m, 0x13, data, 2 + k);
		at += k;
		msg_num(&m, 0x14, at == len, 1);
		e = ask(&m, "board data");
		/* 1 at the end: it doubts the checksum, and uses it anyway */
		if (e && !(at == len && e == 1)) {
			free(b);
			return -1;
		}
	}
	free(b);
	begin(&m, W_CAL_REPORT);
	msg_add(&m, 1, "\0", 1);
	return ask(&m, "calibration");
}

/*
 * Which copy engine (ring in the shared memory) carries what, as the
 * kernel's driver uses them, and into which mode to go: 0, real work.
 */
static int
configure(void)
{
	enum { NONE, IN, OUT, BOTH };	/* seen from us */
	static const uint32_t ce[12][5] = {
		{ 0, OUT, 32, 2048, 0 }, { 1, IN, 32, 2048, 0 },
		{ 2, IN, 64, 2048, 0 }, { 3, OUT, 32, 2048, 0 },
		{ 4, OUT, 256, 256, 8 }, { 5, OUT, 1024, 64, 8 },
		{ 6, BOTH, 32, 16384, 0 }, { 7, 4, 0, 0, 8 },
		{ 8, IN, 32, 2048, 0 }, { 9, IN, 32, 2048, 0 },
		{ 10, IN, 32, 2048, 0 }, { 11, IN, 32, 2048, 0 },
	};
	static const uint32_t svc[][3] = {
		{ 0x104, OUT, 3 }, { 0x104, IN, 2 }, { 0x102, OUT, 3 },
		{ 0x102, IN, 2 }, { 0x101, OUT, 3 }, { 0x101, IN, 2 },
		{ 0x103, OUT, 3 }, { 0x103, IN, 2 }, { 0x100, OUT, 3 },
		{ 0x100, IN, 2 }, { 1, OUT, 0 }, { 1, IN, 2 },
		{ 0xfe00, OUT, 0 }, { 0xfe00, IN, 2 }, { 0x300, OUT, 4 },
		{ 0x300, IN, 1 }, { 0xfe00, OUT, 5 }, { 0x301, IN, 9 },
		{ 0x302, IN, 10 }, { 0x600, IN, 11 }, { 0, 0, 0 },
	};
	static const uint16_t shadow[12][2] = {
		{ 0, 0x3c }, { 3, 0x3c }, { 4, 0x3c }, { 5, 0x3c },
		{ 7, 0x3c }, { 1, 0x40 }, { 2, 0x40 }, { 7, 0x40 },
		{ 8, 0x40 }, { 9, 0x40 }, { 10, 0x40 }, { 11, 0x40 },
	};
	uint8_t b[1 + sizeof(svc)];
	struct msg m;

	begin(&m, W_CFG);
	b[0] = 12;
	memcpy(b + 1, ce, sizeof(ce));
	msg_add(&m, 0x11, b, 1 + sizeof(ce));
	b[0] = sizeof(svc) / sizeof(svc[0]);
	memcpy(b + 1, svc, sizeof(svc));
	msg_add(&m, 0x12, b, 1 + sizeof(svc));
	b[0] = 12;
	memcpy(b + 1, shadow, sizeof(shadow));
	msg_add(&m, 0x13, b, 1 + sizeof(shadow));
	if (ask(&m, "configuration"))
		return -1;
	begin(&m, W_MODE);
	msg_num(&m, 1, 0, 4);
	msg_num(&m, 0x10, 0, 1);
	return ask(&m, "mode");
}

/*
 * The board has no address of its own for the Wi-Fi: make one up, once.
 * "Locally administered" is what the second bit of the first byte says.
 */
static void
address(uint8_t mac[6])
{
	char path[PATH_MAX];
	int fd;

	snprintf(path, sizeof(path), "%s/wlan.mac", statedir);
	if ((fd = open(path, O_RDONLY)) >= 0) {
		ssize_t n = read(fd, mac, 6);

		close(fd);
		if (n == 6 && (mac[0] & 3) == 2)
			return;
	}
	arc4random_buf(mac, 6);
	mac[0] = (mac[0] & 0xfc) | 2;
	if ((fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644)) < 0 ||
	    write(fd, mac, 6) != 6 || fsync(fd) != 0)
		mlog("%s: %s", path, strerror(errno));
	if (fd >= 0)
		close(fd);
}

/* now the kernel's driver can talk to it */
static int
start_driver(void)
{
	uint8_t mac[6];
	int fd, ok;

	address(mac);
	fd = open("/dev/wcn", O_WRONLY);

	ok = fd >= 0 && write(fd, mac, 6) == 6;
	if (!ok)
		mlog("/dev/wcn: %s", strerror(errno));
	if (fd >= 0)
		close(fd);
	return ok ? 0 : -1;
}

int
wlan_run(void)
{
	switch (state) {
	case S_ARRIVED:
		state = arrive() == 0 ? S_WAIT_MSA : S_FAILED;
		break;
	case S_WAIT_MSA:
		if (fw_ready)
			state = S_WAIT_FW;
		else if (msa_ready)
			state = calibrate() == 0 ? S_WAIT_FW : S_FAILED;
		break;
	case S_WAIT_FW:
		if (fw_ready) {
			mlog("the Wi-Fi firmware is ready");
			state = configure() == 0 && start_driver() == 0 ?
			    S_READY : S_FAILED;
		}
		break;
	default:
		break;
	}
	return state == S_READY ? 1 : state == S_FAILED ? -1 : 0;
}
