/*
 * rawlink — fast UNENCRYPTED bulk transfer over UDP.
 *
 * Point-to-point only (e.g. the unoq's USB CDC-NCM link, which has no
 * wire loss and no need for TCP's congestion control, ordering or
 * crypto).  Replaces TCP+TLS-style overhead with sequence numbers, a
 * cumulative+bitmap ACK, selective retransmit and a per-chunk
 * hassh64 integrity hash.
 *
 *   rawlink send [-c CHUNK] [-w WIN] [-r RTO_MS] HOST PORT FILE|-n MIB
 *   rawlink recv [-c CHUNK] [-a N] [-o OUT] PORT
 *
 *   send:  HOST PORT are the receiver's IPv4 address and UDP port.
 *          FILE is the file to send; "-n MIB" sends MIB of a
 *          deterministic xorshift pattern instead (benchmark mode,
 *          nothing is read from disk).
 *   recv:  writes the received file to OUT (default "rawlink.out"),
 *          sends an ACK every -a data datagrams (default 8).
 *
 * Options (both): -c CHUNK payload bytes per datagram (default 8192,
 *          1..65507-16; keep <= 1472 to avoid IP fragmentation on
 *          stacks that don't fragment), -w receiver-window chunks the
 *          sender keeps in flight (default 128, max 256),
 *          -r retransmit timeout ms (default 25), -t idle timeout s
 *          before aborting (default 15, 0 = never).
 *
 * ------------------------------------------------------------------
 * Protocol (all integers big-endian; one datagram = one chunk).
 *
 * DATA 0x01, sender -> receiver:
 *    u8  type=1, u8 flags=0, u16 len, u32 seq, u64 hash, u8 payload[len]
 *    hash = hassh64(seed 0) over the 4-byte seq followed by payload.
 *    A chunk whose hash does not verify is treated as never received.
 *
 * ACK 0x02, receiver -> sender (sent every -a datagrams and on FIN):
 *    u8  type=2, u8 flags=0, u16 rsv, u32 base, u8 bits[32]
 *    base = lowest seq not yet contiguously received; every seq < base
 *    is confirmed delivered.  bit i (byte i/8, mask 1<<(i%8)) of bits
 *    says chunk base+i was received AND hash-verified.  Only seqs in
 *    [base, base+256) are representable, so the sender never runs more
 *    than 256 chunks ahead of the receiver's base.
 *
 * FIN 0x03, sender -> receiver (once every chunk is ACKed):
 *    u8  type=3, u8 flags=0, u16 rsv, u32 nchunks,
 *    u64 total_bytes, u64 file_hash
 *    file_hash = hassh64 stream (seed 0) over the whole file.
 *
 * DONE 0x04, receiver -> sender:
 *    u8  type=4, u8 status (0 ok, 1 size/hash mismatch), u16 rsv,
 *    u64 bytes_written
 *
 * Reliability: the sender keeps at most -w chunks in flight; each ACK
 * frees the chunks it confirms.  Unacked chunks older than -r ms are
 * resent (the link has no loss, so retransmits only fire on socket
 * buffer drops).  The receiver writes chunks at seq*CHUNK offsets via
 * in-order fwrite (its window is exactly the 256-bit ACK bitmap).
 *
 * Integrity: per-chunk hassh64 catches corruption and reordering;
 * the whole-file hassh64 in FIN/DONE catches anything the per-chunk
 * checks miss.  NOT cryptographic — this is a trusted point-to-point
 * link, confidentiality is out of scope by design.
 */
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "../../userland/hassh64/hassh.h"

#define TYPE_DATA 1
#define TYPE_ACK  2
#define TYPE_FIN  3
#define TYPE_DONE 4

#define WINBITS 256		/* ACK bitmap width, chunks */
#define HDATA	16		/* DATA header: 1+1+2+4+8 */
#define HFIN	24		/* FIN:  1+1+2+4+8+8 */
#define HDONE	12		/* DONE: 1+1+2+8 */
#define HACK	40		/* ACK:  1+1+2+4+32 */

#define DEFCHUNK 8192
#define DEFWIN	128
#define DEFRTO	25		/* ms */
#define DEFIDLE 15		/* s */
#define DEFACT	8

static void
die(const char *msg)
{
	fprintf(stderr, "rawlink: %s: %s\n", msg, strerror(errno));
	exit(1);
}

static void
usage(void)
{
	fprintf(stderr,
	    "usage: rawlink send [-c CHUNK] [-w WIN] [-r MS] [-t SEC] HOST PORT FILE|-n MIB\n"
	    "       rawlink recv [-c CHUNK] [-a N] [-t SEC] [-o OUT] PORT\n");
	exit(2);
}

/* ---- big-endian wire helpers ---- */

static void
p16(uint8_t *p, uint16_t v) { p[0] = v >> 8; p[1] = v; }
static void
p32(uint8_t *p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }
static void
p64(uint8_t *p, uint64_t v)
{
	p[0] = v >> 56; p[1] = v >> 48; p[2] = v >> 40; p[3] = v >> 32;
	p[4] = v >> 24; p[5] = v >> 16; p[6] = v >> 8; p[7] = v;
}
static uint16_t
g16(const uint8_t *p) { return (uint16_t)((p[0] << 8) | p[1]); }
static uint32_t
g32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	    ((uint32_t)p[2] << 8) | p[3];
}
static uint64_t
g64(const uint8_t *p)
{
	uint64_t v = 0;
	int i;
	for (i = 0; i < 8; i++)
		v = (v << 8) | p[i];
	return v;
}

static double
now(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

static uint64_t
chunk_hash(uint32_t seq, const unsigned char *p, size_t n)
{
	uint8_t s[4];
	hassh64_state st;
	p32(s, seq);
	hassh64_init(&st, 0);
	hassh64_update(&st, s, 4);
	hassh64_update(&st, p, n);
	return hassh64_digest(&st);
}

/* deterministic per-chunk pattern for -n benchmark mode */
static void
fill_pattern(uint32_t seq, unsigned char *p, size_t n)
{
	uint32_t x = 0x9e3779b9u ^ (seq * 0x85ebca6bu);
	size_t i;

	for (i = 0; i < n; i++) {
		x ^= x << 13;
		x ^= x >> 17;
		x ^= x << 5;
		p[i] = (unsigned char)x;
	}
}

static int
udpsock(int bufsize)
{
	int fd, sz;

	fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0)
		die("socket");
	/* big buffers: in-flight window can exceed the tiny defaults.
	 * sb_max (2 MiB) / sysctl caps silently reject oversize requests,
	 * so walk the size down until both setsockopt calls stick. */
	for (sz = bufsize; sz >= 65536; sz /= 2) {
		if (setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sz, sizeof(sz)) == 0 &&
		    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &sz, sizeof(sz)) == 0)
			break;
	}
#ifdef IP_MTU_DISCOVER
	{
		int md = IP_PMTUDISC_DONT;	/* let the kernel fragment */
		setsockopt(fd, IPPROTO_IP, IP_MTU_DISCOVER, &md, sizeof(md));
	}
#endif
	return fd;
}

/* ---- sender ---- */

struct slot {
	uint32_t seq;
	int used;
	double last_tx;
	size_t pktlen;
	unsigned char *pkt;	/* HDATA + payload, built once */
};

static int
send_main(int argc, char **argv)
{
	const char *host = NULL, *file = NULL;
	long mib = -1;
	int chunk = DEFCHUNK, win = DEFWIN, rto = DEFRTO, idle = DEFIDLE;
	int port = 0, i;
	struct sockaddr_in peer, from;
	int fd, fdin = -1;
	struct slot *slots;
	uint32_t next = 0, nchunks = 0;
	uint64_t total = 0;
	hassh64_state fhs;
	int inflight = 0, fin_sent = 0, done_ok = -1, resends = 0;
	uint32_t last_base = 0;
	int have_ack = 0;
	double t0, last_prog, last_rep;
	uint8_t *rx = malloc(65536 + 64);
	size_t rxcap = 65536;

	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-c") && i + 1 < argc) chunk = atoi(argv[++i]);
		else if (!strcmp(argv[i], "-w") && i + 1 < argc) win = atoi(argv[++i]);
		else if (!strcmp(argv[i], "-r") && i + 1 < argc) rto = atoi(argv[++i]);
		else if (!strcmp(argv[i], "-t") && i + 1 < argc) idle = atoi(argv[++i]);
		else if (!strcmp(argv[i], "-n") && i + 1 < argc) mib = atol(argv[++i]);
		else if (argv[i][0] == '-') usage();
		else if (!host) { host = argv[i]; port = atoi(argv[++i]); }
		else file = argv[i];
	}
	if (!host || !port || (file == NULL) == (mib < 0))
		usage();
	if (chunk < 64 || chunk > 65000 || win < 1 || win > WINBITS)
		usage();
	if (mib >= 0)
		total = (uint64_t)mib << 20;
	else {
		struct stat st;
		if (stat(file, &st) < 0)
			die(file);
		total = st.st_size;
	}
	nchunks = (uint32_t)((total + chunk - 1) / chunk);

	memset(&peer, 0, sizeof(peer));
	peer.sin_family = AF_INET;
	peer.sin_port = htons(port);
	if (inet_pton(AF_INET, host, &peer.sin_addr) != 1) {
		fprintf(stderr, "rawlink: bad host %s\n", host);
		return 2;
	}
	if (mib < 0) {
		fdin = open(file, O_RDONLY);
		if (fdin < 0)
			die(file);
	}
	fd = udpsock(4 * 1024 * 1024);
	if (connect(fd, (struct sockaddr *)&peer, sizeof(peer)) < 0)
		die("connect");

	slots = calloc(win, sizeof(*slots));
	for (i = 0; i < win; i++)
		slots[i].pkt = malloc(HDATA + chunk);
	if (!slots || !rx)
		die("malloc");
	hassh64_init(&fhs, 0);

	t0 = last_prog = last_rep = now();
	while (done_ok < 0) {
		struct pollfd pfd;
		ssize_t n;
		double t = now();

		/* fill the window and send */
		while (inflight < win && next < nchunks &&
		    (!have_ack || next < (uint64_t)last_base + WINBITS)) {
			int s;
			uint32_t seq = next;
			size_t len = chunk;
			uint64_t off = (uint64_t)seq * chunk;
			uint8_t *pay;

			if (off + len > total)
				len = total - off;
			for (s = 0; s < win; s++)
				if (!slots[s].used)
					break;
			if (s == win)
				break;	/* shouldn't happen: inflight<win */
			pay = slots[s].pkt + HDATA;
			if (mib >= 0)
				fill_pattern(seq, pay, len);
			else {
				size_t got = 0;
				while (got < len) {
					ssize_t r = pread(fdin, pay + got, len - got,
					    off + got);
					if (r <= 0)
						die("read");
					got += r;
				}
			}
			hassh64_update(&fhs, pay, len);
			slots[s].pkt[0] = TYPE_DATA;
			p16(slots[s].pkt + 2, len);
			p32(slots[s].pkt + 4, seq);
			p64(slots[s].pkt + 8, chunk_hash(seq, pay, len));
			slots[s].pktlen = HDATA + len;
			slots[s].seq = seq;
			slots[s].used = 1;
			slots[s].last_tx = t;
			if (send(fd, slots[s].pkt, slots[s].pktlen, 0) < 0) {
				if (errno == ECONNREFUSED || errno == ECONNRESET) {
					fprintf(stderr,
					    "rawlink: receiver gone (%s)\n",
					    strerror(errno));
					return 1;
				}
				perror("rawlink: send");
			}
			inflight++;
			next++;
		}

		/* all chunks acked -> FIN, then wait for DONE */
		if (!fin_sent && next >= nchunks && inflight == 0) {
			uint8_t fin[HFIN];
			memset(fin, 0, sizeof(fin));
			fin[0] = TYPE_FIN;
			p32(fin + 4, nchunks);	/* chunk count */
			p64(fin + 8, total);
			p64(fin + 16, hassh64_digest(&fhs));
			if (send(fd, fin, sizeof(fin), 0) < 0)
				die("send fin");
			fin_sent = 1;
			last_prog = now();
		}

		/* retransmit stale unacked chunks */
		for (i = 0; i < win; i++) {
			if (slots[i].used && t - slots[i].last_tx > rto / 1000.0) {
				if (send(fd, slots[i].pkt, slots[i].pktlen, 0) < 0 &&
				    (errno == ECONNREFUSED || errno == ECONNRESET)) {
					fprintf(stderr,
					    "rawlink: receiver gone (%s)\n",
					    strerror(errno));
					return 1;
				}
				slots[i].last_tx = t;
				resends++;
			}
		}

		pfd.fd = fd;
		pfd.events = POLLIN;
		if (poll(&pfd, 1, 2) > 0 && (pfd.revents & POLLIN)) {
			socklen_t fl = sizeof(from);
			n = recvfrom(fd, rx, rxcap, 0, (struct sockaddr *)&from,
			    &fl);
			if (n >= HACK && rx[0] == TYPE_ACK &&
			    !memcmp(&from.sin_addr, &peer.sin_addr,
				sizeof(from.sin_addr))) {
				uint32_t base = g32(rx + 4);
				int b, s2;
				last_base = base;
				have_ack = 1;
				/* every seq < base is confirmed delivered */
				for (s2 = 0; s2 < win; s2++)
					if (slots[s2].used && slots[s2].seq < base) {
						slots[s2].used = 0;
						inflight--;
					}
				for (b = 0; b < WINBITS; b++) {
					if (!(rx[8 + b / 8] & (1 << (b % 8))))
						continue;
					uint32_t seq = base + b;
					int s;
					for (s = 0; s < win; s++)
						if (slots[s].used &&
						    slots[s].seq == seq) {
							slots[s].used = 0;
							inflight--;
							break;
						}
				}
				last_prog = now();
			} else if (n >= HDONE && rx[0] == TYPE_DONE) {
				done_ok = rx[1] == 0;
				fprintf(stderr,
				    "rawlink: receiver %s, %llu bytes\n",
				    done_ok ? "verified ok" : "REPORTED MISMATCH",
				    (unsigned long long)g64(rx + 4));
			}
		}

		t = now();
		if (t - last_rep > 5) {
			last_rep = t;
			fprintf(stderr, "rawlink: %llu/%llu bytes, %d in flight\n",
			    (unsigned long long)(next * (uint64_t)chunk > total ?
				total : next * (uint64_t)chunk),
			    (unsigned long long)total, inflight);
		}
		if (idle && t - last_prog > idle) {
			fprintf(stderr, "rawlink: idle timeout, aborting\n");
			return 1;
		}
	}

	if (fdin >= 0)
		close(fdin);
	close(fd);
	double dt = now() - t0;
	printf("send: %llu bytes in %.3fs = %.1f MB/s (%u chunks, %d resends)%s\n",
	    (unsigned long long)total, dt, total / dt / 1e6, nchunks,
	    resends, done_ok ? "" : " [receiver reported mismatch]");
	return done_ok ? 0 : 1;
}

/* ---- receiver ---- */

struct rslot {
	int valid;
	uint32_t seq;
	uint16_t len;
	unsigned char *buf;
};

static void
build_ack(int fd, const struct sockaddr_in *to, uint32_t base,
    struct rslot *slots)
{
	uint8_t pkt[HACK];
	int i;

	memset(pkt, 0, sizeof(pkt));
	pkt[0] = TYPE_ACK;
	p32(pkt + 4, base);
	for (i = 0; i < WINBITS; i++) {
		uint32_t seq = base + i;
		struct rslot *s = &slots[seq % WINBITS];
		if (s->valid && s->seq == seq)
			pkt[8 + i / 8] |= 1 << (i % 8);
	}
	if (sendto(fd, pkt, sizeof(pkt), 0, (const struct sockaddr *)to,
	    sizeof(*to)) < 0)
		perror("rawlink: sendto ack");
}

static int
recv_main(int argc, char **argv)
{
	int chunk = DEFCHUNK, ackn = DEFACT, idle = DEFIDLE;
	const char *out = "rawlink.out";
	int port = 0, i;
	struct sockaddr_in me, peer;
	int fd, have_peer = 0;
	struct rslot *slots;
	uint8_t *rx;
	uint32_t base = 0, fin_chunks = 0;
	uint64_t fin_total = 0, fin_hash = 0, written = 0;
	int fin_seen = 0;
	FILE *f;
	hassh64_state fhs;
	double t0, last_ack = 0, last_prog;
	long ackcount = 0;
	int status;

	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-c") && i + 1 < argc) chunk = atoi(argv[++i]);
		else if (!strcmp(argv[i], "-a") && i + 1 < argc) ackn = atoi(argv[++i]);
		else if (!strcmp(argv[i], "-t") && i + 1 < argc) idle = atoi(argv[++i]);
		else if (!strcmp(argv[i], "-o") && i + 1 < argc) out = argv[++i];
		else if (argv[i][0] == '-') usage();
		else { port = atoi(argv[i]); }
	}
	if (!port || chunk < 64 || chunk > 65000 || ackn < 1)
		usage();
	if (ackn > 256)
		ackn = 256;

	rx = malloc(chunk + HDATA + 64);
	if (!rx)
		die("malloc");
	slots = calloc(WINBITS, sizeof(*slots));
	for (i = 0; i < WINBITS; i++)
		slots[i].buf = malloc(chunk);
	if (!slots)
		die("malloc");

	memset(&me, 0, sizeof(me));
	me.sin_family = AF_INET;
	me.sin_addr.s_addr = htonl(INADDR_ANY);
	me.sin_port = htons(port);
	fd = udpsock(4 * 1024 * 1024);
	if (bind(fd, (struct sockaddr *)&me, sizeof(me)) < 0)
		die("bind");
	f = fopen(out, "wb");
	if (!f)
		die(out);
	setvbuf(f, NULL, _IOFBF, 1 << 20);
	hassh64_init(&fhs, 0);
	last_prog = now();
	t0 = 0;	/* transfer clock starts at the first packet */
	fprintf(stderr, "rawlink: listening on udp/%d -> %s\n", port, out);

	while (1) {
		struct pollfd pfd = { fd, POLLIN, 0 };
		ssize_t n;
		double t;

		if (poll(&pfd, 1, 2) <= 0 || !(pfd.revents & POLLIN)) {
			t = now();
			/* periodic ACK so the sender's tail never stalls */
			if (have_peer && (fin_seen || ackcount) &&
			    t - last_ack > 0.1) {
				build_ack(fd, &peer, base, slots);
				last_ack = t;
			}
			if (idle && t - last_prog > idle) {
				fprintf(stderr, "rawlink: idle timeout\n");
				return 1;
			}
			continue;
		}
		{
			socklen_t pl = sizeof(peer);
			n = recvfrom(fd, rx, chunk + HDATA + 64, 0,
			    (struct sockaddr *)&peer, &pl);
		}
		if (n < HDATA)
			continue;
		last_prog = now();
		if (!t0)
			t0 = last_prog;

		if (rx[0] == TYPE_DATA) {
			uint16_t len = g16(rx + 2);
			uint32_t seq = g32(rx + 4);
			uint64_t h;
			hassh64_state hs;

			if (len == 0 || len > (uint32_t)chunk ||
			    (size_t)n < HDATA + (size_t)len)
				continue;
			if (!have_peer) {
				have_peer = 1;
				fprintf(stderr, "rawlink: peer %s:%u\n",
				    inet_ntoa(peer.sin_addr),
				    ntohs(peer.sin_port));
			}
			/* verify hash before anything else */
			hassh64_init(&hs, 0);
			{
				uint8_t sb[4];
				p32(sb, seq);
				hassh64_update(&hs, sb, 4);
				hassh64_update(&hs, rx + HDATA, len);
				h = hassh64_digest(&hs);
			}
			if (h != g64(rx + 8)) {
				fprintf(stderr,
				    "rawlink: bad chunk hash seq %u (drop)\n",
				    seq);
				continue;
			}
			if ((int64_t)seq < (int64_t)base ||
			    seq >= base + WINBITS)
				continue;	/* dup or beyond window */
			{
				struct rslot *s = &slots[seq % WINBITS];
				if (s->valid && s->seq == seq)
					goto counted;	/* duplicate */
				s->valid = 1;
				s->seq = seq;
				s->len = len;
				memcpy(s->buf, rx + HDATA, len);
			}
			/* write everything now contiguous */
			while (slots[base % WINBITS].valid &&
			    slots[base % WINBITS].seq == base) {
				struct rslot *s = &slots[base % WINBITS];
				if (fwrite(s->buf, 1, s->len, f) != s->len)
					die("write");
				hassh64_update(&fhs, s->buf, s->len);
				written += s->len;
				s->valid = 0;
				base++;
			}
		counted:
			ackcount++;
			if (ackcount % ackn == 0) {
				build_ack(fd, &peer, base, slots);
				last_ack = now();
			}
		} else if (rx[0] == TYPE_FIN && n >= HFIN) {
			fin_chunks = g32(rx + 4);
			fin_total = g64(rx + 8);
			fin_hash = g64(rx + 16);
			fin_seen = 1;
			build_ack(fd, &peer, base, slots);
			last_ack = now();
		} else {
			continue;
		}

		/* complete? all nchunks written (base counts them) */
		if (fin_seen && base >= fin_chunks) {
			status = 0;
			if (written != fin_total ||
			    hassh64_digest(&fhs) != fin_hash) {
				status = 1;
				fprintf(stderr,
				    "rawlink: MISMATCH wrote %llu want %llu\n",
				    (unsigned long long)written,
				    (unsigned long long)fin_total);
			}
			{
				uint8_t done[HDONE];
				memset(done, 0, sizeof(done));
				done[0] = TYPE_DONE;
				done[1] = status;
				p64(done + 4, written);
				sendto(fd, done, sizeof(done), 0,
				    (struct sockaddr *)&peer, sizeof(peer));
			}
			fflush(f);
			fclose(f);
			double dt = now() - t0;
			printf("recv: %llu bytes in %.3fs = %.1f MB/s (%u chunks)%s\n",
			    (unsigned long long)written, dt,
			    written / dt / 1e6, base,
			    status ? " HASH/SIZE MISMATCH" : "");
			return status;
		}
	}
}

int
main(int argc, char **argv)
{
	if (argc < 2)
		usage();
	if (!strcmp(argv[1], "send"))
		return send_main(argc - 1, argv + 1);
	if (!strcmp(argv[1], "recv"))
		return recv_main(argc - 1, argv + 1);
	usage();
}
