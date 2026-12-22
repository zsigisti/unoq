/*
 * btd: bring up the Qualcomm WCN3988.  The kernel has switched its supplies
 * on.  Here: the power pulses on the TX line, the patch ("rampatch") and the
 * settings ("NVM"), both from linux-firmware's qca directory, and the fast
 * baud rate.  Command numbers and file layout are those Linux's btqca and
 * hci_qca drivers use.  MIT license, see LICENSE.
 */
#include <sys/stat.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "btd.h"

#define QCA_PATCH	0xfc00
#define  PATCH_VERSION	0x19
#define  PATCH_SEGMENT	0x1e
#define QCA_BAUD	0xfc48
#define  BAUD_115200	0
#define  BAUD_3000000	14
#define SEGMENT		243

#define PULSE_OFF	0xc0
#define PULSE_ON	0xfc

#define NVM_HCI		17
#define NVM_SLEEP	27

static int
patch_cmd(const uint8_t *body, size_t n)
{
	uint8_t b[3 + 255];

	put16(b, QCA_PATCH);
	b[2] = (uint8_t)n;
	memcpy(b + 3, body, n);
	return h4_send(H4_CMD, b, 3 + n);
}

/* wait for the vendor event { 0, kind, ... }; its data length or -1 */
static int
vendor_event(uint8_t kind, uint8_t *data, size_t size)
{
	int64_t end = now_ms() + 2000;
	uint8_t ev[300];
	size_t len;

	while (now_ms() < end) {
		int type = h4_recv(ev, sizeof(ev), &len, (int)(end - now_ms()));

		if (type < 0)
			return -1;
		if (type != H4_EVT || ev[0] != EVT_VENDOR || len < 4)
			continue;		/* e.g. command complete */
		if (ev[2] != 0 || ev[3] != kind) {
			bdbg("vendor event %02x %02x", ev[2], ev[3]);
			continue;
		}
		len -= 4;
		if (len > size)
			len = size;
		memcpy(data, ev + 4, len);
		return (int)len;
	}
	errno = ETIMEDOUT;
	return -1;
}

static uint8_t *
load(const char *path, size_t *np)
{
	struct stat st;
	uint8_t *p = NULL;
	int fd = open(path, O_RDONLY | O_CLOEXEC);

	if (fd < 0 || fstat(fd, &st) < 0 || st.st_size < 28 ||
	    st.st_size > 1 << 20 || (p = malloc((size_t)st.st_size)) == NULL ||
	    read(fd, p, (size_t)st.st_size) != st.st_size) {
		blog("%s: %s", path, errno ? strerror(errno) : "bad file");
		free(p);
		p = NULL;
	} else
		*np = (size_t)st.st_size;
	if (fd >= 0)
		close(fd);
	return p;
}

static int
download(const uint8_t *p, size_t n, int quiet)
{
	uint8_t b[2 + SEGMENT], res;

	while (n > 0) {
		size_t k = n < SEGMENT ? n : SEGMENT;

		b[0] = PATCH_SEGMENT;
		b[1] = (uint8_t)k;
		memcpy(b + 2, p, k);
		if (patch_cmd(b, k + 2) < 0)
			return -1;
		p += k;
		n -= k;
		/* a quiet download only answers the last segment */
		if (quiet && n > 0)
			continue;
		if (vendor_event(0x04, &res, 1) != 1 || res != 0) {
			blog("firmware segment refused, %zu bytes left", n);
			return -1;
		}
	}
	return 0;
}

/* Adjust the settings: our baud rate, and no sleeping between packets */
static void
nvm_edit(uint8_t *p, size_t n, uint8_t baud)
{
	size_t i = 4, end;

	if (p[0] == 4)			/* several sets: the first counts */
		i += 4;
	if (p[i - 4] != 2)
		return;
	end = i + (get32(p + i - 4) >> 8);
	if (end > n)
		end = n;
	while (i + 12 <= end) {
		unsigned tag = get16(p + i), len = get16(p + i + 2);
		uint8_t *d = p + i + 12;

		if (i + 12 + len > end)
			break;
		if (tag == NVM_HCI && len >= 3) {
			d[0] &= 0x7f;
			d[2] = baud;
		} else if (tag == NVM_SLEEP && len >= 1)
			d[0] &= 0xfe;
		i += 12 + len;
	}
}

static int
pulse(int baud, uint8_t c, int ms)
{
	if (h4_speed(baud, 0) < 0 || h4_raw(&c, 1) < 0)
		return -1;
	usleep((useconds_t)ms * 1000);
	return 0;
}

int
qca_start(const char *fwdir, int fast)
{
	uint8_t v[12], *p, baud = fast ? BAUD_3000000 : BAUD_115200;
	unsigned soc, rom;
	char path[256];
	size_t n;
	int r, tries;

	for (tries = 0;; tries++) {
		if (pulse(2400, PULSE_OFF, 20) < 0 ||
		    pulse(115200, PULSE_ON, 100) < 0)
			return -1;
		h4_flush();
		if (h4_speed(115200, 1) < 0 ||
		    patch_cmd(&(uint8_t){ PATCH_VERSION }, 1) < 0)
			return -1;
		if ((r = vendor_event(0x02, v, sizeof(v))) == 12)
			break;
		if (tries == 2) {
			blog("the Bluetooth chip does not answer");
			return -1;
		}
		usleep(100000);
	}
	soc = get32(v + 8);
	rom = get16(v + 6);
	blog("WCN3988: product %#x, chip %#x, ROM %#x, patch %#x", get32(v),
	    soc, rom, get16(v + 4));
	rom = (rom & 0xf00) >> 5 | (rom & 0xf);

	if (fast) {
		uint8_t b[4] = { QCA_BAUD & 0xff, QCA_BAUD >> 8, 1, baud };

		if (h4_send(H4_CMD, b, 4) < 0)
			return -1;
		usleep(5000);		/* sent, and taken in by the chip */
		if (h4_speed(3000000, 1) < 0)
			return -1;
		usleep(5000);
	}

	snprintf(path, sizeof(path), "%s/apbtfw%02x.tlv", fwdir, rom);
	if ((p = load(path, &n)) == NULL)
		return -1;
	r = download(p, n, p[14] == 1 || p[14] == 3);
	free(p);
	if (r < 0)
		return -1;
	usleep(10000);
	snprintf(path, sizeof(path), "%s/apnv%02x.bin", fwdir, rom);
	if ((p = load(path, &n)) == NULL)
		return -1;
	nvm_edit(p, n, baud);
	r = download(p, n, 0);
	free(p);
	return r;
}
