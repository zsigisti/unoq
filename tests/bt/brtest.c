/*
 * btd's classic half without a radio: a pretend speaker answers the HCI
 * commands and packets, on a pretend clock.  With -DFUZZ: random packets.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "br.h"

static int passed, failed;
#define OK(c) do { if (c) passed++; else { failed++; \
	printf("FAIL %s:%d: %s\n", __func__, __LINE__, #c); } } while (0)

/* ---- the world ---- */
int verbose; bdaddr_t hci_addr;
static int64_t clk = 1000;
int64_t now_ms(void) { return clk; }
const char *addr_str(const bdaddr_t *a)
{ static char s[18]; snprintf(s, 18, "%02x%02x", a->b[1], a->b[0]); return s; }
static char lastlog[300];
void blog(const char *f, ...)
{ va_list ap; va_start(ap, f); vsnprintf(lastlog, 300, f, ap); va_end(ap); }
void bdbg(const char *f, ...) { va_list ap; char b[300]; va_start(ap, f); vsnprintf(b, 300, f, ap); va_end(ap); }
void btd_restart(const char *w) { printf("restart: %s\n", w); abort(); }
static struct { timer_fn f; void *a; int64_t at; } tm[64];
void timer_del(timer_fn f, void *a)
{ for (int i = 0; i < 64; i++) if (tm[i].f == f && tm[i].a == a) tm[i].f = NULL; }
void timer_set(timer_fn f, void *a, int ms)
{ int i = 0; timer_del(f, a); while (i < 64 && tm[i].f) i++;
  if (i == 64) abort();
  tm[i].f = f; tm[i].a = a; tm[i].at = clk + ms; }
static int npaired; static const char *pairerr; static int nseen, ndone; static const char *doneerr;
static int saved;
void ctl_br_paired(const char *e) { npaired++; pairerr = e; }
void ctl_br_seen(const bdaddr_t *a, const uint8_t *cod, const char *n, int r)
{ (void)a; (void)r; nseen += cod[1] == 4 && !strcmp(n, "Box"); }
void ctl_play_done(const char *e) { ndone++; doneerr = e; }
static size_t src_left; static uint32_t src_n;
void ctl_play_room(void)
{ uint8_t b[4096]; size_t n = play_room(); if (n > sizeof b) n = sizeof b;
  if (n > src_left) n = src_left; n &= ~(size_t)3;
  for (size_t i = 0; i < n; i += 4) { int16_t v = (int16_t)(src_n++ % 2000 * 10 - 10000);
	memcpy(b + i, &v, 2); memcpy(b + i + 2, &v, 2); }
  play_write(b, n); src_left -= n; if (src_left == 0 && n) play_end(); }
void ctl_event(const char *f, ...) { (void)f; }
int spk_save(void) { saved++; return 0; }
/* /dev/audio0: sndleft bytes of 7s to play */
static int sndready, sndask, sndleft;
void snd_state(int r, int a)
{ sndready = r; sndask = a; if (!r) sndleft = 0; }
int snd_read(void *b, size_t n)
{ if (sndleft <= 0) return 0; memset(b, 7, n); sndleft -= (int)n; return 1; }
int hci_cmd(uint16_t op, const void *p, size_t n, uint8_t *r, size_t *rn)
{ (void)p; (void)n; if (op == HCI_OP(4, 5)) { memcpy(r, "\0\4\0\10\0\10\0", 7); *rn = 7; } return 0; }

/* ---- the speaker ---- */
static struct { int kind; size_t n; uint8_t b[1200]; } q[256]; static unsigned qh, qt;
static void push(int kind, const void *p, size_t n)
{ if (qt - qh == 256 || n > 1200) return; q[qt & 255].kind = kind; q[qt & 255].n = n;
  memcpy(q[qt++ & 255].b, p, n); }
#define EV(code, ...) push(code, (const uint8_t[]){ __VA_ARGS__ }, sizeof((const uint8_t[]){ __VA_ARGS__ }))
#define A 1, 2, 3, 4, 5, 6
static const bdaddr_t box = { { A } };
static struct { int absent, has_key, no_sbc, refuse_start, silent; unsigned frames, packets, seqbad, maxq;
	uint16_t seq; int started, suspended, media, configured; uint8_t rej; } sp;
static uint16_t cid_sig, cid_media, peer_cid;
static uint8_t spkey[16] = { 9, 9, 9 };

#ifndef FUZZ
static void acl(uint16_t cid, const uint8_t *d, size_t n)
{ uint8_t b[1200]; put16(b, 7 | 2 << 12); put16(b + 2, (unsigned)n + 4); put16(b + 4, (unsigned)n);
  put16(b + 6, cid); memcpy(b + 8, d, n); push(0x100, b, n + 8); }
#define ACL(cid, ...) acl(cid, (const uint8_t[]){ __VA_ARGS__ }, sizeof((const uint8_t[]){ __VA_ARGS__ }))
#endif

void hci_post(uint16_t op, const void *vp, size_t n, hci_cb cb, void *a)
{
	const uint8_t *p = vp; (void)n; (void)a; (void)cb; (void)p;
#ifndef FUZZ
	switch (op) {
	case HCI_OP(1, 1): EV(0x22, 1, A, 1, 0, 0, 0, 0, 0, 0, 200);
		push(0x2f, "\1\1\2\3\4\5\6\1\0\x14\4\x24\0\0\xc8\4\x09" "Box\0", 21); break;
	case HCI_OP(1, 5): if (sp.absent) EV(3, 4, 0, 0, A, 1, 0); else EV(3, 0, 7, 0, A, 1, 0); break;
	case HCI_OP(1, 9): OK(p[6] == 0); EV(3, 0, 7, 0, A, 1, 0); break;
	case HCI_OP(1, 0x0a): sp.rej++; break;
	case HCI_OP(1, 0x11): EV(0x17, A); break;
	case HCI_OP(1, 0x0b): if (sp.has_key && !memcmp(p + 6, spkey, 16)) EV(6, 0, 7, 0); else EV(6, 6, 7, 0); break;
	case HCI_OP(1, 0x0c): EV(0x31, A); break;
	case HCI_OP(1, 0x2b): EV(0x32, A, 3, 0, 0); EV(0x33, A, 1, 2, 3, 0); break;
	case HCI_OP(1, 0x34): EV(6, 0x18, 7, 0); break;
	case HCI_OP(1, 0x2c): { uint8_t k[23] = { A }; memcpy(k + 6, spkey, 16); k[22] = 4; sp.has_key = 1;
		EV(0x36, 0, A); push(0x18, k, 23); EV(6, 0, 7, 0); break; }
	case HCI_OP(1, 0x13): EV(8, 0, 7, 0, 1); break;
	case HCI_OP(1, 6): EV(5, 0, 7, 0, 0x16); break;
	}
#endif
}

#ifndef FUZZ
static void speaker(uint16_t cid, const uint8_t *p, size_t n)
{
	if (cid == 1) {
		unsigned id = p[1]; static int nchan;
		if (p[0] == 2) { OK(get16(p + 4) == 25); peer_cid = get16(p + 6);
			uint16_t mine = (uint16_t)(0x50 + nchan++ % 32);
			if (!cid_sig) cid_sig = peer_cid; else cid_media = peer_cid;
			ACL(1, 3, id, 8, 0, 0, 0, p[6], p[7], 1, 0, 0, 0);
			ACL(1, 3, id, 8, 0, mine, 0, p[6], p[7], 0, 0, 0, 0);
			ACL(1, 4, 9, 8, 0, p[6], p[7], 0, 0, 1, 2, 0x7f, 3); }
		else if (p[0] == 3 && get16(p + 8) == 0) { if (!cid_sig) cid_sig = get16(p + 4); else cid_media = get16(p + 4);
			ACL(1, 4, 9, 8, 0, p[4], p[5], 0, 0, 1, 2, 0x7f, 3); }
		else if (p[0] == 4) { uint16_t lc = cid_media ? cid_media : cid_sig;
			ACL(1, 5, id, 6, 0, (uint8_t)lc, (uint8_t)(lc >> 8), 0, 0, 0, 0); }
		return;
	}
	if ((p[0] & 0x80) && n > 100) {
		OK(n <= 0x37f && p[13] == 0x9c); sp.packets++; sp.frames += p[12];
		sp.seqbad += sp.packets > 1 && (uint16_t)(p[2] << 8 | p[3]) != (uint16_t)(sp.seq + 1);
		sp.seq = (uint16_t)(p[2] << 8 | p[3]); return; }
	uint8_t t = p[0] & 0xf0, w = p[1];
	if (p[0] & 3) { if (w == 3) sp.configured = (p[0] & 3) == 2; return; }
	if (sp.silent) return;
	switch (w) {
	case 1: ACL(cid_sig, (uint8_t)(t | 2), 1, 1 << 2, 0x08, 2 << 2, 0x08, 3 << 2 | 2, 8); break;
	case 2: if (p[2] >> 2 == 1 || sp.no_sbc) ACL(cid_sig, (uint8_t)(t | 2), 2, 1, 0, 7, 8, 0, 2, 1, 2, 3, 4, 5, 6); /* AAC */
		else ACL(cid_sig, (uint8_t)(t | 2), 2, 1, 0, 7, 6, 0, 0, 0xff, 0xff, 2, 35); break;
	case 3: OK(p[2] >> 2 == 2 && n == 14 && p[10] == 0x21 && p[11] == 0x15 && p[13] == 35); /* fallthrough */
	case 6: ACL(cid_sig, (uint8_t)(t | 2), w); break;
	case 7: if (sp.refuse_start) ACL(cid_sig, (uint8_t)(t | 3), 7, 8, 0x31); else { sp.started++; ACL(cid_sig, (uint8_t)(t | 2), 7); } break;
	case 9: sp.suspended++; ACL(cid_sig, (uint8_t)(t | 2), 9); break;
	}
}
#endif

int h4_send(uint8_t t, const void *vp, size_t n)
{
	const uint8_t *b = vp; (void)t; (void)b;
#ifndef FUZZ
	EV(0x13, 1, 7, 0, 1, 0);
	OK(n - 4 == get16(b + 2) && get16(b + 4) == n - 8);
	speaker(get16(b + 6), b + 8, n - 8);
#else
	volatile uint8_t x = 0; for (size_t i = 0; i < n; i++) x ^= b[i];
#endif
	return 0;
}

static void pump(void)
{ for (int k = 0; qh != qt && k < 100000; k++) { int kind = q[qh & 255].kind; size_t n = q[qh & 255].n; uint8_t *b = malloc(n);
	memcpy(b, q[qh++ & 255].b, n);
	if (kind == 0x100) br_acl(get16(b), b + 4, n - 4);
	else if (kind == 0x13) br_sent(get16(b + 1), get16(b + 3));
	else br_event((uint8_t)kind, b, n);
	free(b); } }
static void run(int ms)
{ for (; ms > 0; ms -= 5) { pump(); clk += 5;
	for (int i = 0; i < 64; i++) if (tm[i].f && tm[i].at <= clk) { timer_fn f = tm[i].f; tm[i].f = NULL; f(tm[i].a); pump(); } } pump(); }
static void reset(void)
{ while (links) { uint8_t e[4] = { 0, (uint8_t)links->handle, (uint8_t)(links->handle >> 8), 8 }; br_event(5, e, 4); }
  while (spks) spk_del(spks); br_pair_stop(); br_inquiry(0);
  { uint8_t none[11] = { 4, 0, 0, A, 1, 0 }; br_event(3, none, 11); br_event(1, none, 1); }
  play_abort(); qh = qt = 0; memset(tm, 0, sizeof tm); memset(&sp, 0, sizeof sp);
  cid_sig = cid_media = 0; npaired = ndone = saved = 0; pairerr = doneerr = NULL; }

#ifndef FUZZ
static void pair(void) { br_pair(&box, "Box"); run(1000); OK(npaired == 1 && !pairerr); }

int main(void)
{
	br_init();
	/* find, pair, play a second, rest */
	br_inquiry(1); run(50); OK(nseen == 1); br_inquiry(0);
	pair(); OK(spks && spks->have_key && spks->keytype == 4 && !memcmp(spks->key, spkey, 16) && saved);
	OK(links && av_ready(links) == 1);
	src_left = 4 * 44100; src_n = 0; OK(play_begin() == 0); OK(play_begin() < 0); run(1300);
	OK(ndone == 1 && !doneerr && src_left == 0); OK(sp.started == 1 && av_ready(links) == 2);
	OK(sp.frames * 128 >= 44100 && sp.seqbad == 0);
	run(5000); OK(sp.suspended == 1 && av_ready(links) == 1);
	unsigned f = sp.frames; OK(f * 128 < 44100 * 6); run(20000); OK(sp.frames == f);
	/* /dev/audio0: wakes the speaker, plays, lets it rest; btctl play goes first */
	OK(sndready && sndask); f = sp.started; sp.frames = 0; sndleft = 4 * 44100; snd_wanted(); OK(!sndask); run(1300);
	OK(sndleft <= 0 && sp.started == (int)f + 1 && sp.frames * 128 >= 44100); run(5000); OK(av_ready(links) == 1 && sndready && sndask);
	sndleft = 4 * 44100 * 5; snd_wanted(); run(500); { int l = sndleft; src_left = 4 * 44100; ndone = 0; OK(play_begin() == 0); run(900);
	  OK(ndone == 0 && sndleft == l); run(400); OK(ndone == 1); run(200); OK(sndleft < l); } sndleft = 0; run(5000); OK(av_ready(links) == 1);
	/* rate over a longer time: 20 s of sound take 20 s */
	src_left = 4 * 44100 * 20; ndone = 0; sp.frames = 0; play_begin(); run(19000); OK(ndone == 0); run(1200); OK(ndone == 1);
	/* the speaker goes in the middle, and comes back when it can */
	src_left = 4 * 44100 * 9; ndone = 0; play_begin(); run(500); sp.absent = 1; cid_sig = cid_media = 0;
	EV(5, 0, 7, 0, 8); run(100); OK(ndone == 1 && doneerr && !links && !sndready && play_begin() < 0); run(60000); OK(!links);
	sp.absent = 0; run(15000); OK(links && links->encrypted && av_ready(links) == 1);
	/* it calls us and sets the stream up from its side */
	sp.absent = 1; cid_sig = cid_media = 0; EV(5, 0, 7, 0, 8); run(5000); OK(!links); sp.silent = 1;
	{ uint8_t c[11] = { A, 0x14, 4, 0x24, 1 }; push(4, c, 10); } run(2000); OK(links && links->encrypted);
	ACL(1, 2, 1, 4, 0, 25, 0, 0x60, 0); run(100); OK(cid_sig);
	ACL(cid_sig, 0x10, 1); ACL(cid_sig, 0x20, 2, 4); ACL(cid_sig, 0x30, 3, 4, 8, 1, 0, 7, 6, 0, 0, 0x21, 0x15, 2, 40); run(50); OK(sp.configured);
	ACL(cid_sig, 0x40, 6, 4); run(20); ACL(1, 2, 2, 4, 0, 25, 0, 0x61, 0); run(100); OK(cid_media && av_ready(links) == 1);
	ACL(cid_sig, 0x50, 7, 4); run(50); OK(av_ready(links) == 2);
	/* no such service, and none at all for strangers */
	{ struct chan *c = links->chans; int k = 0; for (; c; c = c->next) k++; ACL(1, 2, 3, 4, 0, 23, 0, 0x62, 0); run(20);
	  int j = 0; for (c = links->chans; c; c = c->next) j++; OK(j == k); }
	reset();
	{ uint8_t c[11] = { A, 0x14, 4, 0x24, 1 }; push(4, c, 10); } run(100); OK(sp.rej == 1 && !links);
	/* it lost its key: once, then left alone */
	pair(); sp.has_key = 0; spkey[0]++; cid_sig = cid_media = 0; EV(5, 0, 7, 0, 8); run(30000); OK(spks->stale && !links);
	reset();
	sp.absent = 1; br_pair(&box, "Box"); run(500); OK(npaired == 1 && pairerr && !spks); reset();
	sp.no_sbc = 1; pair(); run(3000); OK(links && av_ready(links) == 0 && play_begin() < 0); reset();
	sp.refuse_start = 1; pair(); src_left = 40000; play_begin(); run(500); OK(ndone == 1 && doneerr); reset();
	sp.silent = 1; pair(); run(6500); OK(strstr(lastlog, "disconnected") || strstr(lastlog, "answer")); reset();
	printf("brtest: %d passed, %d failed\n", passed, failed);
	return failed != 0;
}
#else
int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n);
int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n)
{
	static int init; if (!init++) br_init();
	if (n < 2) return 0;
	uint8_t mode = d[0]; d++, n--;
	(void)ndone; (void)pairerr; (void)doneerr; (void)npaired; (void)nseen; (void)push; (void)peer_cid; (void)spkey; (void)failed; (void)passed; (void)run;
	spks = calloc(1, sizeof *spks); spks->addr = box; spks->have_key = spks->keep = 1;
	if (mode & 1) { br_pair(&box, "x"); }
	else br_update();
	if (mode & 2) { uint8_t c[11] = { 0, 7, 0, A, 1, 0 }; br_event(3, c, 11); }
	if (mode & 4) { uint8_t c[4] = { 0, 7, 0, 1 }; br_event(8, c, 4); }
	if (mode & 8) { src_left = 100000; play_begin(); }
	while (n >= 2) {
		uint8_t kind = d[0]; size_t k = d[1]; d += 2, n -= 2; if (k > n) k = n;
		if (kind < 0xb0) {	/* a whole packet, on a channel that may exist */
			uint8_t *x = malloc(k + 4); put16(x, (unsigned)k);
			put16(x + 2, kind & 3 ? 0x3f + (kind & 3) : 1); memcpy(x + 4, d, k);
			br_acl(7 | 2 << 12, x, k + 4); free(x);
		} else if (kind < 0xc0) run(k * 10);
		else { uint8_t *x = malloc(k ? k : 1); memcpy(x, d, k);
			if (kind < 0xd0) br_acl((uint16_t)(7 | (kind & 3) << 12), x, k);
			else if (kind < 0xd4) br_sent(7, (unsigned)k);
			else { static const uint8_t c[] = { 1, 2, 3, 4, 5, 6, 8, 0x16, 0x17, 0x18, 0x22, 0x2f, 0x30, 0x31, 0x33, 0x34 };
				br_event(c[kind & 15], x, k); }
			free(x); }
		if (mode & 8 && play_begin() == 0) src_left = 50000;
		d += k, n -= k;
	}
	reset(); return 0;
}
#endif
