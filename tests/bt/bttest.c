/*
 * btd's logic without a radio, built for the host with the sanitizers
 * (tests/bt/run.sh):  the crypto against the Core specification's sample
 * data, pairing against ourselves in both roles, HID reports, and with
 * -DFUZZ random packets.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "btd.h"

static int failed, passed;
#define OK(c) do { if (c) passed++; else { failed++; \
	printf("FAIL %s:%d: %s\n", __func__, __LINE__, #c); } } while (0)

/* ---- the world around conn.c, smp.c, att.c, hog.c ---- */

extern int smp_auth;
bdaddr_t hci_addr = { { 1, 2, 3, 4, 5, 0xc2 } };
unsigned hci_acl_mtu = 27, hci_acl_slots = 4;
static int agent, told, tolderr, wrong;
static int ask_what[2]; static uint32_t ask_v[2]; static struct conn *ask_c[2];
static int nask;
static char evlog[4096];
struct bond *bonds; const char *store_dir;

void btd_restart(const char *w) { printf("restart: %s\n", w); abort(); }
int ctl_agent(struct conn *c) { (void)c; return agent; }
static int opened; static char typed[64];
int term_open(struct conn *c) { opened++; c->term = malloc(1); return 0; }
void term_close(struct conn *c) { free(c->term); c->term = NULL; }
void term_input(struct conn *c, const uint8_t *p, size_t n)
{ (void)c; snprintf(typed, sizeof(typed), "%.*s", (int)n, (const char *)p); }
void term_room(struct conn *c) { (void)c; }
void ctl_ask(struct conn *c, int w, uint32_t v)
{ if (nask < 2) { ask_what[nask] = w; ask_v[nask] = v; ask_c[nask++] = c; } }
void ctl_paired(struct conn *c, const char *e)
{ (void)c; told++; if (e) tolderr++; }
void ctl_connected(struct conn *c) { (void)c; }
void ctl_closed(struct conn *c, int w) { (void)c; (void)w; }
void ctl_advert(uint8_t t, const bdaddr_t *a, const uint8_t *d, size_t n, int r)
{ (void)t; (void)a; (void)r; volatile uint8_t x = 0;
  for (size_t i = 0; i < n; i++) x ^= d[i]; }
static void evt(const char *f, va_list ap)
{ size_t n = strlen(evlog); if (n < 3900) { vsnprintf(evlog + n, 4096 - n, f, ap);
  strcat(evlog, "\n"); } }
void ctl_event(const char *f, ...) { (void)f; }
void ctl_input_event(const char *f, ...)
{ va_list ap; va_start(ap, f); evt(f, ap); va_end(ap); }
int store_save(void) { return 0; }
/* the classic half has its own test, brtest.c */
int br_event(uint8_t c, const uint8_t *p, size_t n) { (void)c; (void)p; (void)n; return 0; }
void br_acl(uint16_t h, const uint8_t *p, size_t n) { (void)h; (void)p; (void)n; }
int br_sent(uint16_t h, unsigned k) { (void)h; (void)k; return 0; }
struct bond *bond_find(uint8_t t, const bdaddr_t *a)
{ struct bond *b;
  for (b = bonds; b && (b->type != t || memcmp(&b->addr, a, 6)); b = b->next) ;
  return b; }
struct bond *bond_add(uint8_t t, const bdaddr_t *a)
{ struct bond *b = bond_find(t, a); if (b) return b;
  b = calloc(1, sizeof(*b)); b->type = t; b->addr = *a; b->next = bonds;
  return bonds = b; }
static void bonds_free(void)
{ while (bonds) { struct bond *b = bonds; bonds = b->next; hog_drop(b); free(b); } }
void timer_set(timer_fn f, void *a, int ms) { (void)f; (void)a; (void)ms; }
void timer_del(timer_fn f, void *a) { (void)f; (void)a; }

/* packets in flight, and HCI commands */
static struct pkt { struct conn *to; uint16_t op; size_t n; uint8_t b[600]; }
    q[512];
static int qh, qt;
static struct conn *peer_of(struct conn *c)
{ return conns && c == conns ? conns->next : conns; }

#ifdef FUZZ
int h4_send(uint8_t t, const void *p, size_t n)
{ (void)t; volatile uint8_t x = 0; for (size_t i = 0; i < n; i++)
	x ^= ((const uint8_t *)p)[i]; return 0; }
void hci_post(uint16_t op, const void *p, size_t n, hci_cb cb, void *a)
{ (void)op; (void)p; (void)n; (void)cb; (void)a; }
#else
/* a fragment of ours arrives at the other side as is */
int h4_send(uint8_t t, const void *p, size_t n)
{ const uint8_t *b = p; struct conn *c; (void)t;
  for (c = conns; c && c->handle != (get16(b) & 0xfff); c = c->next) ;
  if (c == NULL || qt - qh == 512) abort();
  struct pkt *k = &q[qt++ & 511]; k->to = peer_of(c); k->op = 0; k->n = n;
  memcpy(k->b, b, n);
  put16(k->b, k->to->handle | (get16(b) & 0x3000));
  uint8_t done[5] = { 1 }; put16(done + 1, c->handle); put16(done + 3, 1);
  k = &q[qt++ & 511]; k->to = c; k->op = 1; k->n = 5; memcpy(k->b, done, 5);
  return 0; }
void hci_post(uint16_t op, const void *p, size_t n, hci_cb cb, void *a)
{ struct conn *c; (void)cb; (void)a;
  if (n < 2) return;
  for (c = conns; c && c->handle != get16(p); c = c->next) ;
  if (c == NULL) return;
  struct pkt *k = &q[qt++ & 511]; k->to = c; k->op = op; k->n = n;
  memcpy(k->b, p, n); }
#endif

static struct conn *mkconn(uint16_t h, int central)
{ struct conn *c = calloc(1, sizeof(*c)); c->handle = h; c->central = (uint8_t)central;
  c->own.b[0] = central ? 0x11 : 0x22; c->own.b[5] = 0xc0;
  c->addr.b[0] = central ? 0x22 : 0x11; c->addr.b[5] = 0xc0;
  c->own_type = (uint8_t)!central; c->type = (uint8_t)central; c->mtu = 23;
  c->next = conns; conns = c; att_start(c); return c; }

static void closeall(void)
{ while (conns) { uint8_t b[4] = { 0 }; put16(b + 1, conns->handle); b[3] = 0x13;
	conn_event(0x05, b, 4); } qh = qt = 0; }

#ifndef FUZZ
static uint8_t link_key[16];
static int corrupt = -1, hit_encrypted;

static void run(void)
{
	while (qh != qt) {
		struct pkt k = q[qh++ & 511];
		uint8_t ev[16] = { 0 };

		if (k.op == 0) {
			if (corrupt >= 0 && corrupt-- == 0) {
				k.b[k.n - 1] ^= 1;
				hit_encrypted = k.to->encrypted;
			}
			conn_acl(get16(k.b), k.b + 4, k.n - 4);
		} else if (k.op == 1)
			conn_event(0x13, k.b, k.n);
		else if (k.op == HCI_OP(8, 0x19)) {	/* start encryption */
			memcpy(link_key, k.b + 12, 16);
			ev[0] = 5;
			put16(ev + 1, peer_of(k.to)->handle);
			memcpy(ev + 3, k.b + 2, 10);
			conn_event(EVT_LE_META, ev, 13);
		} else if (k.op == HCI_OP(8, 0x1a) || k.op == HCI_OP(8, 0x1b)) {
			int ok = k.op == HCI_OP(8, 0x1a) &&
			    !memcmp(link_key, k.b + 2, 16);
			struct conn *a = k.to, *b = peer_of(k.to);

			ev[0] = ok ? 0 : 0x3d;
			ev[3] = (uint8_t)ok;
			put16(ev + 1, a->handle);
			conn_event(0x08, ev, 4);
			put16(ev + 1, b->handle);
			conn_event(0x08, ev, 4);
		}
	}
}

/* pair with ourselves; how the "person" acts: 0 right, 1 wrong */
static void pair(const char *what, int sc, int want_ask)
{
	(void)what;
	int f0 = failed;
	smp_auth = sc ? 9 : 1;
	agent = 1; told = tolderr = nask = 0;
	struct conn *p = mkconn(2, 0), *c = mkconn(1, 1);
	run();
	OK(c->mtu == LE_MTU && p->mtu == LE_MTU);
	smp_pair(c);
	run();
	OK(nask == 2);
	for (int i = 0; i < nask; i++) {
		int other = !i;

		if (ask_what[i] == ASK_COMPARE) {
			OK(ask_v[0] == ask_v[1]);
			smp_answer(ask_c[i], !(wrong && i), 0);
		} else if (ask_what[i] == ASK_ENTER)
			smp_answer(ask_c[i], 1, ask_v[other] ^ (uint32_t)wrong);
		run();
	}
	OK(nask == 2 && (ask_what[0] == want_ask || ask_what[1] == want_ask));
	if (wrong || corrupt == -2) {
		OK(told == 2 && tolderr == 2 && !bonds);
		OK(!c->mitm && !p->mitm);
	} else {
		OK(told == 2 && !tolderr);
		OK(c->encrypted && p->encrypted && c->mitm && p->mitm);
		OK(c->bond && p->bond && c->bond != p->bond);
		OK(c->bond && p->bond && c->bond->sc == sc &&
		    !memcmp(c->bond->ltk, p->bond->ltk, 16) &&
		    c->bond->ediv == p->bond->ediv);
	}
	if (failed != f0) printf("  in pairing \"%s\"\n", what);
	closeall();
	bonds_free();
	wrong = 0;
}

static int att_err; static uint8_t att_last[64]; static size_t att_n;
static void answer(struct conn *c, int err, const uint8_t *p, size_t n, void *a)
{ (void)c; (void)a; att_err = err; att_n = n < 64 ? n : 64;
  if (n) memcpy(att_last, p, att_n); }
#define ATT(c, ...) (att_err = -9, att_req(c, (const uint8_t[]){ __VA_ARGS__ }, \
	sizeof((const uint8_t[]){ __VA_ARGS__ }), answer, NULL), run(), att_err)

/* the terminal: found by anyone, opened only by a verified device */
static void test_terminal(void)
{
	struct conn *p, *c;

	for (int how = 0; how < 3; how++) {	/* none, unverified, verified */
		agent = 1; told = tolderr = nask = opened = 0; typed[0] = 0;
		smp_auth = 9;
		p = mkconn(2, 0); c = mkconn(1, 1); run();
		OK(ATT(c, 0x06, 1, 0, 0xff, 0xff, 0, 0x28, 0x9e, 0xca, 0xdc,
		    0x24, 0x0e, 0xe5, 0xa9, 0xe0, 0x93, 0xf3, 0xa3, 0xb5, 1, 0,
		    0x40, 0x6e) == 0 && att_last[1] == 7 && att_last[3] == 12);
		OK(ATT(c, 0x08, 7, 0, 12, 0, 3, 0x28) == 0 && att_n == 44 &&
		    att_last[1] == 21);
		OK(ATT(c, 0x04, 9, 0, 9, 0) == 0 && att_last[1] == 2 &&
		    att_n == 20);
		OK(ATT(c, 0x04, 12, 0, 12, 0) == 0 && att_last[1] == 1 &&
		    att_last[4] == 2 && att_last[5] == 0x29);
		if (how == 1)
			p->encrypted = 1;
		if (how == 2) {
			smp_pair(c); run();
			OK(nask == 2);
			smp_answer(ask_c[0], 1, 0); run();
			smp_answer(ask_c[1], 1, 0); run();
			OK(p->mitm);
		}
		int want = how == 2 ? 0 : 0x05;
		OK(ATT(c, 0x12, 9, 0, 'l', 's') == want);
		OK(!strcmp(typed, how == 2 ? "ls" : ""));
		OK(ATT(c, 0x0a, 12, 0) == want);
		OK(ATT(c, 0x08, 1, 0, 0xff, 0xff, 2, 0x29) == want);
		OK(ATT(c, 0x12, 12, 0, 1, 0) == want);
		OK(opened == (how == 2) && !p->term == (how != 2));
		typed[0] = 0;
		att_cmd(c, (const uint8_t[]){ 0x52, 9, 0, 'x' }, 4); run();
		OK(!strcmp(typed, how == 2 ? "x" : ""));
		OK(ATT(c, 0x12, 12, 0, 0, 0) == want && !p->term);
		closeall(); bonds_free();
	}
}

static void test_pairing(void)
{
	pair("compare", 1, ASK_COMPARE);
	pair("old method, passkey", 0, ASK_SHOW);
	wrong = 1; pair("compare, no", 1, ASK_COMPARE);
	wrong = 1; pair("old method, wrong passkey", 0, ASK_ENTER);

	/* nobody there to confirm: refused as peripheral */
	agent = 0; told = tolderr = 0; smp_auth = 9;
	struct conn *p = mkconn(2, 0), *c = mkconn(1, 1);
	run(); smp_pair(c); run();
	OK(told == 1 && tolderr == 1 && !bonds && !p->encrypted);
	closeall();
	/* one bit wrong in any of the packets: never a pairing with success on
	 * both sides and different keys, never a crash */
	for (int i = 0; i < 60; i++) {
		agent = 1; told = tolderr = nask = 0;
		smp_auth = i & 1 ? 9 : 1;
		p = mkconn(2, 0); c = mkconn(1, 1); run();
		corrupt = i / 2; hit_encrypted = 0;
		smp_pair(c); run();
		for (int k = 0; k < nask; k++) {
			smp_answer(ask_c[k], ask_what[k] != ASK_COMPARE ||
			    ask_v[0] == ask_v[1], nask == 2 ? ask_v[!k] : 0);
			run();
		}
		/* (on an encrypted link the radio drops a changed packet) */
		OK(hit_encrypted || !(c->bond && p->bond) ||
		    !memcmp(c->bond->ltk, p->bond->ltk, 16));
		OK(!c->encrypted || c->bond == NULL ||
		    !memcmp(c->bond->ltk, link_key, 16) || !c->bond->sc);
		corrupt = -1;
		closeall(); bonds_free();
	}
}

/* ---- the specification's sample data, least significant byte first ---- */
static void rev(uint8_t *p, const char *hex)
{ size_t n = strlen(hex) / 2; for (size_t i = 0; i < n; i++) { unsigned v;
	sscanf(hex + 2 * i, "%2x", &v); p[n - 1 - i] = (uint8_t)v; } }

static void test_crypto(void)
{
	uint8_t u[32], v[32], w[32], x[16], y[16], a1[7], a2[7], r[16], e[16],
	    o[16], o2[16], io[3], irk[16], pr[3], h[3];

	rev(u, "20b003d2f297be2c5e2c83a7e9f9a5b9eff49111acf4fddbcc0301480e359de6");
	rev(v, "55188b3d32f6bb9a900afcfbeed4e72a59cb9ac2f19d7cfb6b4fdd49f47fc5fd");
	rev(x, "d5cb8454d177733effffb2ec712baeab");
	rev(y, "a6e8e7cc25a75f6e216583f7ff3dc4cf");
	smp_f4(u, v, x, 0, o);
	rev(e, "f2c916f107a9bd1cf1eda1bea974872d");
	OK(!memcmp(o, e, 16));
	OK(smp_g2(u, v, x, y) == 0x2f9ed5baU % 1000000);
	rev(w, "ec0234a357c8ad05341010a60a397d9b99796b13b4f866f1868d34f373bfa698");
	rev(a1, "0056123737bfce");
	rev(a2, "00a713702dcfc1");
	smp_f5(w, x, y, a1, a2, o, o2);
	rev(e, "2965f176a1084a02fd3f6a20ce636e20");
	OK(!memcmp(o, e, 16));
	rev(e, "6986791169d7cd23980522b594750a38");
	OK(!memcmp(o2, e, 16));
	rev(r, "12a3343bb453bb5408da42d20c2d0fc8");
	rev(io, "010102");
	smp_f6(o, x, y, r, io, a1, a2, o2);
	rev(e, "e3c473989cd0e8c5d26c0b09da958f61");
	OK(!memcmp(o2, e, 16));
	rev(irk, "ec0234a357c8ad05341010a60a397d9b");
	rev(pr, "708194");
	smp_ah(irk, pr, h);
	OK(h[0] == 0xaa && h[1] == 0xfb && h[2] == 0x0d);
	static const uint8_t preq[7] = { 1, 1, 0, 0, 0x10, 7, 7 },
	    pres[7] = { 2, 3, 0, 0, 8, 0, 5 };
	bdaddr_t ia = { { 0xa6, 0xa5, 0xa4, 0xa3, 0xa2, 0xa1 } },
	    ra = { { 0xb6, 0xb5, 0xb4, 0xb3, 0xb2, 0xb1 } };
	uint8_t k[16] = { 0 };
	rev(r, "5783d52156ad6f0e6388274ec6702ee0");
	smp_c1(k, r, preq, pres, 1, &ia, 0, &ra, o);
	rev(e, "1e1e3fef878988ead2a74dc5bef13b86");
	OK(!memcmp(o, e, 16));
	uint8_t r1[16] = { 0x88, 0x77, 0x66, 0x55, 0x44, 0x33, 0x22, 0x11 },
	    r2[16] = { 0, 0xff, 0xee, 0xdd, 0xcc, 0xbb, 0xaa, 0x99 };
	smp_s1(k, r1, r2, o);
	rev(e, "9a1fe1f0e8b0f49b5b4216ae796da062");
	OK(!memcmp(o, e, 16));
	/* Diffie-Hellman: both get the same, a point off the curve is refused */
	uint8_t p1[32], p2[32], q1[64], q2[64], s1[32], s2[32];
	OK(p256_newkey(p1, q1) == 0 && p256_newkey(p2, q2) == 0);
	OK(p256_dh(p1, q2, s1) == 0 && p256_dh(p2, q1, s2) == 0 &&
	    !memcmp(s1, s2, 32));
	q2[40] ^= 1;
	OK(p256_dh(p1, q2, s1) < 0);
	memset(q2, 0, 64);
	OK(p256_dh(p1, q2, s1) < 0);
	/* sample private key and public x from the specification */
	rev(p1, "3f49f6d4a3c55f3874c9b3e3d2103f504aff607beb40b7995899b8a6cd3c1abd");
	OK(p256_pub(p1, q1) == 0 && !memcmp(q1, u, 32));
}

/* ---- HID ---- */
static struct hid_map m;
static void ek(void *a, int u, int d) { ctl_input_event("%sk%d,%d", (char *)a, u, d); }
static void ec(void *a, int u, int d) { ctl_input_event("%sc%d,%d", (char *)a, u, d); }
static void eb(void *a, int u, int d) { ctl_input_event("%sb%d,%d", (char *)a, u, d); }
static void em(void *a, int x, int y, int w, int p)
{ ctl_input_event("%sm%d,%d,%d,%d", (char *)a, x, y, w, p); }
static const struct hid_out o = { ek, ec, eb, em };
#define IN(id, ...) (evlog[0] = 0, hid_input(&m, id, (const uint8_t[]){ __VA_ARGS__ }, \
	sizeof((const uint8_t[]){ __VA_ARGS__ }), &o, ""), evlog)
#define IS(s, want) do { const char *g_ = (s); if (strcmp(g_, want)) { failed++; \
	printf("FAIL line %d: got \"%s\"\n", __LINE__, g_); } else passed++; } while (0)

static void test_hid(void)
{
	/* the boot keyboard of HID 1.11, appendix E.6 */
	static const uint8_t kbd[] = { 5,1,9,6,0xa1,1,5,7,0x19,0xe0,0x29,0xe7,
	    0x15,0,0x25,1,0x75,1,0x95,8,0x81,2,0x95,1,0x75,8,0x81,1,0x95,5,
	    0x75,1,5,8,0x19,1,0x29,5,0x91,2,0x95,1,0x75,3,0x91,1,0x95,6,0x75,
	    8,0x15,0,0x25,0x65,5,7,0x19,0,0x29,0x65,0x81,0,0xc0 };
	OK(hid_parse(&m, kbd, sizeof(kbd)) == 2);
	IS(IN(0, 2, 0, 4, 0, 0, 0, 0, 0), "k4,1\nk225,1\n");
	IS(IN(0, 0, 0, 4, 5, 0, 0, 0, 0), "k5,1\nk225,0\n");
	IS(IN(0, 0, 0, 1, 1, 1, 1, 1, 1), "");		/* rollover */
	IS(IN(0, 0, 0, 0, 5, 0, 0, 0, 0), "k4,0\n");
	evlog[0] = 0; hid_release(&m, &o, ""); IS(evlog, "k5,0\n");

	/* mouse: id 3, 5 buttons, 12-bit x y, wheel, AC pan */
	static const uint8_t mouse[] = { 5,1,9,2,0xa1,1,0x85,3,9,1,0xa1,0,5,9,
	    0x19,1,0x29,5,0x15,0,0x25,1,0x75,1,0x95,5,0x81,2,0x75,3,0x95,1,
	    0x81,1,5,1,9,0x30,9,0x31,0x16,1,0xf8,0x26,0xff,7,0x75,12,0x95,2,
	    0x81,6,9,0x38,0x15,0x81,0x25,0x7f,0x75,8,0x95,1,0x81,6,5,0xc,
	    0x0a,0x38,2,0x95,1,0x81,6,0xc0,0xc0 };
	OK(hid_parse(&m, mouse, sizeof(mouse)) == 4);
	IS(IN(3, 1, 0xff, 0x5f, 0x00, 0, 0), "b1,1\nm-1,5,0,0\n");
	IS(IN(3, 1, 0, 0, 0, 0xff, 2), "m0,0,-1,2\n");
	IS(IN(3, 0, 0, 0, 0, 0, 0), "b1,0\n");
	IS(IN(4, 1, 1, 1, 1, 1, 1), "");		/* not its id */

	/* media keys as an array of 16-bit usages, and as single bits */
	static const uint8_t media[] = { 5,0xc,9,1,0xa1,1,0x85,1,0x15,0,0x26,
	    0xff,3,0x19,0,0x2a,0xff,3,0x75,16,0x95,1,0x81,0,0x85,2,0x25,1,
	    0x75,1,0x95,3,9,0xe9,9,0xea,9,0xcd,0x81,2,0x95,5,0x81,1,0xc0 };
	OK(hid_parse(&m, media, sizeof(media)) == 2);
	IS(IN(1, 0xe9, 0), "c233,1\n");
	IS(IN(1, 0xea, 0), "c233,0\nc234,1\n");
	IS(IN(1, 0, 0), "c234,0\n");
	IS(IN(2, 5), "c233,1\nc205,1\n");
	IS(IN(2, 0), "c233,0\nc205,0\n");

	/* all keys as bits, in one report with a 6-key array in another */
	static const uint8_t nkro[] = { 5,1,9,6,0xa1,1,0x85,1,5,7,0x19,0,0x29,
	    0x67,0x15,0,0x25,1,0x75,1,0x95,0x68,0x81,2,0x85,2,0x19,0,0x29,
	    0x65,0x25,0x65,0x75,8,0x95,6,0x81,0,0xc0 };
	OK(hid_parse(&m, nkro, sizeof(nkro)) == 2);
	IS(IN(1, 0x10, 0,0,0,0,0,0,0,0,0,0,0,0), "k4,1\n");
	IS(IN(2, 5, 4, 0, 0, 0, 0), "k5,1\n");
	IS(IN(1, 0, 0,0,0,0,0,0,0,0,0,0,0,0), "");	/* the other holds it */
	IS(IN(2, 0, 0, 0, 0, 0, 0), "k4,0\nk5,0\n");
	OK(hid_parse(&m, kbd, 20) >= 0);
	OK(hid_parse(&m, (const uint8_t[]){ 0x26, 1 }, 2) < 0);
}

int
main(void)
{
	test_crypto();
	test_hid();
	test_pairing();
	test_terminal();
	printf("bttest: %d passed, %d failed\n", passed, failed);
	return failed != 0;
}
#else
int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n);
int
LLVMFuzzerTestOneInput(const uint8_t *d, size_t n)
{
	static const struct hid_out none = { 0 };
	(void)none; (void)peer_of; (void)q; (void)qh; (void)rand;
	if (n < 2) return 0;
	uint8_t mode = d[0]; d++, n--;
	evlog[0] = 0;
	agent = mode >> 6 & 1;
	struct conn *c = mkconn(1, mode >> 7);
	c->bond = bond_add(c->type, &c->addr);
	if (mode & 1) { c->encrypted = 1; hog_start(c); }
	if (mode & 2) smp_pair(c);
	/* records: kind, length, bytes */
	while (n >= 2 && conns) {
		uint8_t kind = d[0]; size_t k = d[1];
		d += 2, n -= 2;
		if (k > n) k = n;
		uint8_t *copy = malloc(k + 4 + 1);
		if (kind < 0xc0) {	/* a whole L2CAP packet */
			put16(copy, (unsigned)k);
			put16(copy + 2, kind & 1 ? CID_ATT : kind & 2 ? CID_SMP :
			    CID_SIG);
			memcpy(copy + 4, d, k);
			uint8_t *x = malloc(k + 4); memcpy(x, copy, k + 4);
			conn_acl(1 | 2 << 12, x, k + 4); free(x);
		} else if (kind < 0xd0) {
			uint8_t *x = malloc(k ? k : 1); memcpy(x, d, k);
			conn_acl((uint16_t)(1 | (kind & 1) << 12), x, k); free(x);
		} else if (kind < 0xe0 && c == conns && c->smp)
			smp_answer(c, kind & 1, k * 4001u);
		else if (k > 0) {
			uint8_t *x = malloc(k); memcpy(x, d, k);
			conn_event(kind < 0xf0 ? EVT_LE_META : kind == 0xf0 ? 5 :
			    kind == 0xf1 ? 8 : kind == 0xf2 ? 0x30 : 0x13, x, k);
			free(x);
		}
		free(copy);
		d += k, n -= k;
	}
	closeall();
	bonds_free();
	return 0;
}
#endif
