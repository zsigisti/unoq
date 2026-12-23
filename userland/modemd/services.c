/*
 * What the modem wants from us: its settings files (rmtfs), firmware and
 * scratch files (a kind of TFTP) and a list of which part of it does what
 * (servreg).  MIT license.  The protocols are described by the source of
 * linux-msm's rmtfs, tqftpserv and pd-mapper (BSD licenses).
 */
#include <sys/stat.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "modemd.h"

/* ---- settings: whole sectors through a shared piece of memory ---- */

#define RMTFS_ADDR	0x89b01000u
#define RMTFS_SIZE	0x200000u
#define SECTOR		512u
#define MAXFILE		(16u << 20)

static int memfd;
static const char *const files[] = { "modem_fs1", "modem_fs2", "modem_fsg",
	"modem_fsc" };
#define NFILES		4
static int filefd[NFILES] = { -1, -1, -1, -1 };

static int
file_open(const char *path, size_t n)
{
	char p[256];

	for (int i = 0; i < NFILES; i++) {
		if (n != 6 + strlen(files[i]) || memcmp(path, "/boot/", 6) ||
		    memcmp(path + 6, files[i], n - 6))
			continue;
		if (filefd[i] < 0) {
			snprintf(p, sizeof(p), "%s/%s", statedir, files[i]);
			filefd[i] = open(p, O_RDWR | O_CREAT, 0600);
		}
		return filefd[i] < 0 ? -1 : i;
	}
	return -1;
}

static int
sectors(int fd, int write, uint32_t sector, uint32_t phys, uint32_t count)
{
	static uint8_t b[64 * SECTOR];
	off_t at = (off_t)sector * SECTOR;

	if (phys < RMTFS_ADDR || phys - RMTFS_ADDR > RMTFS_SIZE ||
	    count > RMTFS_SIZE / SECTOR ||
	    count * SECTOR > RMTFS_SIZE - (phys - RMTFS_ADDR) ||
	    at + count * SECTOR > MAXFILE)
		return -1;
	phys -= RMTFS_ADDR;
	while (count > 0) {
		uint32_t k = count < 64 ? count : 64;
		size_t n = k * SECTOR;
		ssize_t r;

		if (write) {
			if (pread(memfd, b, n, phys) != (ssize_t)n ||
			    pwrite(fd, b, n, at) != (ssize_t)n)
				return -1;
		} else {
			if ((r = pread(fd, b, n, at)) < 0)
				return -1;
			memset(b + r, 0, n - (size_t)r);
			if (pwrite(memfd, b, n, phys) != (ssize_t)n)
				return -1;
		}
		count -= k;
		phys += (uint32_t)n;
		at += (off_t)n;
	}
	return 0;
}

void
rmtfs_input(struct from who, const uint8_t *p, size_t n)
{
	const uint8_t *a, *d, *v;
	size_t la = 0, ld, lv;
	struct msg m;
	int r;

	msg_start(&m, QMI_RESP, QMI_TXN(p), QMI_ID(p));
	a = tlv(p, n, 1, &la);
	switch (QMI_ID(p)) {
	case 1:				/* open */
		r = a ? file_open((const char *)a, la) : -1;
		if (verbose || r < 0)
			mlog("rmtfs: open %.*s: %d", a ? (int)la : 0,
			    a ? (const char *)a : "", r);
		msg_result(&m, r < 0);
		if (r >= 0)
			msg_num(&m, 0x10, (uint64_t)r, 4);
		break;
	case 2:				/* close */
		msg_result(&m, 0);
		break;
	case 3:				/* read or write */
		d = tlv(p, n, 2, &ld);
		v = tlv(p, n, 3, &lv);
		r = -1;
		if (a && la == 4 && get(a, 4) < NFILES &&
		    filefd[get(a, 4)] >= 0 && d && ld == 1 && v && lv >= 1 &&
		    lv >= 1u + 12u * v[0]) {
			r = 0;
			for (int i = 0; i < v[0] && r == 0; i++)
				r = sectors(filefd[get(a, 4)], d[0],
				    get(v + 1 + 12 * i, 4),
				    get(v + 5 + 12 * i, 4),
				    get(v + 9 + 12 * i, 4));
			if (d[0])
				fsync(filefd[get(a, 4)]);
		}
		if (verbose || r)
			mlog("rmtfs: %s file %u: %d", d && d[0] ? "write" :
			    "read", a ? get(a, 1) : 99, r);
		msg_result(&m, r != 0);
		break;
	case 4:				/* where is the memory? */
		d = tlv(p, n, 2, &ld);
		r = d && ld == 4 && get(d, 4) <= RMTFS_SIZE;
		msg_result(&m, !r);
		if (r)
			msg_num(&m, 0x10, RMTFS_ADDR, 8);
		break;
	case 5:				/* any errors? */
		msg_result(&m, 0);
		msg_num(&m, 0x10, 0, 1);
		break;
	default:
		mlog("rmtfs: unknown request %u", QMI_ID(p));
		msg_result(&m, 2);
	}
	qrtr_send(PORT_RMTFS, who, m.b, msg_end(&m));
}

/* ---- which part of the modem does what ---- */

/* from modemr.jsn and modemuw.jsn, which come with the firmware */
static const struct { const char *service, *domain; } domains[] = {
	{ "tms/servreg", "msm/modem/root_pd" },
	{ "gps/gps_service", "msm/modem/root_pd" },
	{ "kernel/elf_loader", "msm/modem/wlan_pd" },
	{ "tms/servreg", "msm/modem/wlan_pd" },
	{ "wlan/fw", "msm/modem/wlan_pd" },
};

void
servreg_input(struct from who, const uint8_t *p, size_t n)
{
	uint8_t list[400];
	const uint8_t *a;
	size_t la = 0, at = 1;
	struct msg m;

	msg_start(&m, QMI_RESP, QMI_TXN(p), QMI_ID(p));
	a = tlv(p, n, 1, &la);
	if (QMI_ID(p) != 0x21) {
		if (QMI_ID(p) == 0x24)
			mlog("servreg: a part of the modem restarts: %.*s",
			    a ? (int)la : 0, a ? (const char *)a : "");
		msg_result(&m, QMI_ID(p) == 0x24 ? 0 : 2);
		qrtr_send(PORT_SERVREG, who, m.b, msg_end(&m));
		return;
	}
	list[0] = 0;
	for (size_t i = 0; a && i < sizeof(domains) / sizeof(domains[0]); i++) {
		size_t k = strlen(domains[i].domain);

		if (la != strlen(domains[i].service) ||
		    memcmp(a, domains[i].service, la))
			continue;
		list[0]++;
		list[at] = (uint8_t)k;
		memcpy(list + at + 1, domains[i].domain, k);
		memcpy(list + at + 1 + k, "\xb4\0\0\0\0\0\0\0\0", 9); /* 180 */
		at += 1 + k + 9;
	}
	if (verbose || list[0] == 0)
		mlog("servreg: who does %.*s? %u", a ? (int)la : 0,
		    a ? (const char *)a : "", list[0]);
	msg_result(&m, a == NULL ? 2 : 0);
	msg_num(&m, 0x10, list[0], 2);
	msg_num(&m, 0x11, 1, 2);
	if (list[0])
		msg_add(&m, 0x12, list, at);
	qrtr_send(PORT_SERVREG, who, m.b, msg_end(&m));
}

/* ---- files ---- */

struct session {
	struct session *next;
	uint32_t port;
	struct from who;
	int	 fd, writing;
	uint32_t blksize, window, block;
	off_t	 start, size;		/* what is to be read */
	int64_t	 used;
	char	 name[96];
};
static struct session *sessions;
static uint32_t next_port = PORT_SESSION;
#define MAXBLOCK	8000u

static void
tftp_error(uint32_t port, struct from who, int code, const char *text)
{
	uint8_t b[64] = { 0, 5, 0, (uint8_t)code };
	size_t n = strlen(text);

	memcpy(b + 4, text, n + 1);
	qrtr_send(port, who, b, 5 + n);
}

static void
session_end(struct session *s)
{
	for (struct session **q = &sessions; *q; q = &(*q)->next)
		if (*q == s) {
			*q = s->next;
			break;
		}
	if (s->writing)
		fsync(s->fd);
	close(s->fd);
	free(s);
}

/* our file for a name of theirs */
static int
tftp_open(const char *name, int writing)
{
	static const char *const ro[] = { "/readonly/firmware/image/",
	    "/readonly/vendor/firmware/", "/readonly/vendor/firmware_mnt/image/" };
	char p[300];
	size_t k;

	if (strlen(name) > 90 || strstr(name, "..") != NULL)
		return errno = EACCES, -1;
	if (strncmp(name, "/readwrite/", 11) == 0) {
		int at = snprintf(p, sizeof(p), "%s/rw/", statedir);

		for (name += 11; *name; name++)
			p[at++] = *name == '/' ? '_' : *name;
		p[at] = 0;
		return open(p, writing ? O_RDWR | O_CREAT : O_RDONLY, 0600);
	}
	if (writing)
		return errno = EACCES, -1;
	for (int i = 0; i < 3; i++)
		if (strncmp(name, ro[i], k = strlen(ro[i])) == 0) {
			snprintf(p, sizeof(p), "%s/%s", fwdir, name + k);
			return open(p, O_RDONLY);
		}
	return errno = ENOENT, -1;
}

void
tftp_input(struct from who, const uint8_t *p, size_t n)
{
	const char *name, *mode, *end = (const char *)p + n, *q;
	long long rsize = -1, seek = 0;
	int writing, options = 0, tsize = 0;
	struct session *s;
	uint8_t oack[256] = { 0, 6 };
	size_t at = 2;
	struct stat st;

	if (n < 6 || p[0] != 0 || (p[1] != 1 && p[1] != 2) || p[n - 1] != 0)
		return;
	writing = p[1] == 2;
	name = (const char *)p + 2;
	mode = name + strlen(name) + 1;
	if (mode >= end)
		return;
	if (sessions != NULL) {		/* forget those that went quiet */
		struct session *t = sessions, *nx;

		for (; t; t = nx) {
			nx = t->next;
			if (now_ms() - t->used > 30000)
				session_end(t);
		}
	}
	if ((s = calloc(1, sizeof(*s))) == NULL)
		return;
	s->port = next_port++;
	s->who = who;
	s->writing = writing;
	s->blksize = 512;
	s->window = 1;
	s->used = now_ms();
	strlcpy(s->name, name, sizeof(s->name));
	if ((s->fd = tftp_open(name, writing)) < 0 || fstat(s->fd, &st) < 0) {
		mlog("tftp: %s %s: %s", writing ? "write" : "read", name,
		    strerror(errno));
		tftp_error(s->port, who, errno == ENOENT ? 1 : 2, "no");
		if (s->fd >= 0)
			close(s->fd);
		free(s);
		return;
	}
	for (q = mode + strlen(mode) + 1; q < end; ) {
		const char *opt = q, *val = q + strlen(q) + 1;
		long long v;

		if (val >= end)
			break;
		q = val + strlen(val) + 1;
		v = strtoll(val, NULL, 10);
		options = 1;
		if (strcmp(opt, "blksize") == 0) {
			s->blksize = v < 8 ? 8 : v > MAXBLOCK ? MAXBLOCK :
			    (uint32_t)v;
			v = s->blksize;
		} else if (strcmp(opt, "wsize") == 0) {
			s->window = v < 1 ? 1 : v > 64 ? 64 : (uint32_t)v;
			v = s->window;
		} else if (strcmp(opt, "rsize") == 0)
			rsize = v;
		else if (strcmp(opt, "seek") == 0)
			seek = v < 0 ? 0 : v;
		else if (strcmp(opt, "tsize") == 0) {
			if (!writing)
				v = st.st_size;
			tsize = 1;
		} else if (strcmp(opt, "timeoutms") != 0)
			continue;
		if (at + strlen(opt) + 24 < sizeof(oack)) {
			at += (size_t)snprintf((char *)oack + at, 100, "%s",
			    opt) + 1;
			at += (size_t)snprintf((char *)oack + at, 24, "%lld",
			    v) + 1;
		}
	}
	(void)tsize;
	s->start = seek;
	s->size = st.st_size > seek ? st.st_size - seek : 0;
	if (rsize >= 0 && rsize < s->size)
		s->size = rsize;
	if (verbose)
		mlog("tftp: %s %s, %lld at %lld, blocks of %u times %u",
		    writing ? "write" : "read", name, (long long)s->size,
		    seek, s->blksize, s->window);
	s->next = sessions;
	sessions = s;
	if (options)
		qrtr_send(s->port, who, oack, at);
	else if (writing)
		qrtr_send(s->port, who, "\0\4\0\0", 4);
	else			/* as if it had acknowledged block 0 */
		session_input(s->port, who, (const uint8_t *)"\0\4\0\0", 4);
}

static void
reader(struct session *s, uint32_t acked)
{
	static uint8_t b[4 + MAXBLOCK];
	uint32_t full;

	/* block numbers have 16 bits; follow them beyond */
	full = (s->block & ~0xffffu) | acked;
	if (full + 0x8000 < s->block)
		full += 0x10000;
	s->block = full;
	if ((off_t)full * s->blksize > s->size) {
		session_end(s);		/* it has the short last block */
		return;
	}
	for (uint32_t k = full; k < full + s->window; k++) {
		off_t at = (off_t)k * s->blksize;
		size_t want = s->size - at < (off_t)s->blksize ?
		    (size_t)(s->size - at) : s->blksize;
		ssize_t r = pread(s->fd, b + 4, want, s->start + at);

		if (r != (ssize_t)want) {
			tftp_error(s->port, s->who, 0, "read error");
			session_end(s);
			return;
		}
		b[0] = 0;
		b[1] = 3;
		b[2] = (uint8_t)((k + 1) >> 8);
		b[3] = (uint8_t)(k + 1);
		qrtr_send(s->port, s->who, b, 4 + want);
		if (want < s->blksize)
			break;
	}
}

void
session_input(uint32_t port, struct from who, const uint8_t *p, size_t n)
{
	struct session *s;
	uint32_t block;

	for (s = sessions; s && s->port != port; s = s->next)
		;
	if (s == NULL || who.node != s->who.node || who.port != s->who.port ||
	    n < 4 || p[0] != 0)
		return;
	s->used = now_ms();
	block = (uint32_t)p[2] << 8 | p[3];
	if (p[1] == 5) {		/* 9: it only wanted the size */
		if (block != 9)
			mlog("tftp: %s: the modem gave up (%u)", s->name,
			    block);
		session_end(s);
	} else if (p[1] == 4 && !s->writing)
		reader(s, block);
	else if (p[1] == 3 && s->writing) {
		uint8_t ack[4] = { 0, 4, p[2], p[3] };

		if (block != ((s->block + 1) & 0xffff))
			return;
		if ((off_t)s->block * s->blksize > MAXFILE ||
		    pwrite(s->fd, p + 4, n - 4, s->start + (off_t)s->block *
		    s->blksize) != (ssize_t)(n - 4)) {
			tftp_error(port, who, 3, "write error");
			session_end(s);
			return;
		}
		s->block++;
		if (s->block % s->window == 0 || n - 4 < s->blksize)
			qrtr_send(port, who, ack, 4);
		if (n - 4 < s->blksize)
			session_end(s);
	}
}

int
services_init(void)
{
	char p[256];

	if (mkdir(statedir, 0700) < 0 && errno != EEXIST)
		return -1;
	snprintf(p, sizeof(p), "%s/rw", statedir);
	if (mkdir(p, 0700) < 0 && errno != EEXIST)
		return -1;
	return memfd = open("/dev/rmtfs", O_RDWR);
}
