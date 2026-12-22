/*
 * btd: pairing (Core spec, vol 3 part H), in both roles: LE Secure
 * Connections, and the older method for devices that know no other.
 * MIT license, see LICENSE.
 */
#include <stdlib.h>
#include <string.h>
#include "btd.h"

enum { PAIR_REQ = 1, PAIR_RSP, CONFIRM, RANDOM, FAILED, ENC_INFO, CENTRAL_ID,
	ID_INFO, ID_ADDR, SIGN_INFO, SEC_REQ, PUBLIC_KEY, DHKEY_CHECK };
enum { E_PASSKEY = 1, E_AUTH = 3, E_CONFIRM, E_NOPAIR, E_KEYSIZE, E_CMD,
	E_UNSPEC, E_REPEAT, E_PARAM, E_DHKEY, E_NUMERIC };
#define AUTH_BOND	0x01
#define AUTH_MITM	0x04
#define AUTH_SC		0x08
#define KEY_ENC		0x01
#define KEY_ID		0x02

int smp_auth = AUTH_BOND | AUTH_SC;	/* the tests turn SC off */

struct smp {
	struct conn *c;
	int	 init;			/* we started it (we are central) */
	uint8_t	 preq[7], pres[7];	/* as sent */
	uint8_t	 expect;		/* the PDU that must come next */
	int	 sc;
	enum { JUST_WORKS, COMPARE, PEER_ENTERS, WE_ENTER } how;
	int	 round;			/* of 20, with a passkey */
	int	 have_answer;		/* the person answered */
	uint32_t passkey;
	uint8_t	 priv[32], pub[64], peer[64], dh[32];
	uint8_t	 tk[16];		/* passkey, as a 128-bit number */
	uint8_t	 rnd[16], prnd[16], pconf[16];
	int	 have_pconf, have_check;
	uint8_t	 pcheck[16];
	uint8_t	 mackey[16], ltk[16];
	int	 keyed;			/* encrypted with the new key */
	uint8_t	 want;			/* keys still to come from the peer */
	uint8_t	 nb_ltk[16], nb_rand[8], nb_irk[16];	/* new bond */
	uint16_t nb_ediv;
	int	 got_ltk, got_irk, got_addr;
	uint8_t	 id_type;
	bdaddr_t id_addr;
};

static void
smp_send(struct conn *c, uint8_t code, const void *p, size_t n)
{
	uint8_t b[65];

	b[0] = code;
	if (n)
		memcpy(b + 1, p, n);
	l2cap_send(c, CID_SMP, b, 1 + n);
}

static const char *
reason(int code)
{
	switch (code) {
	case E_PASSKEY: return "no number was entered";
	case E_AUTH: return "the device cannot pair securely enough";
	case E_CONFIRM: return "wrong number";
	case E_NOPAIR: return "the device does not accept pairing now";
	case E_REPEAT: return "too many attempts, wait a little";
	case E_DHKEY: return "the check of the keys failed";
	case E_NUMERIC: return "the numbers differ";
	case -1: return "timeout";
	case -2: return "the connection was lost";
	case -3: return "encryption failed";
	default: return "the device refused";
	}
}

static void
smp_timeout(void *arg)
{
	struct conn *c = arg;

	ctl_paired(c, reason(-1));
	smp_free(c);
	conn_close(c, 0x05);
}

void
smp_free(struct conn *c)
{
	struct smp *s = c->smp;

	timer_del(smp_timeout, c);
	if (s == NULL)
		return;
	c->smp = NULL;
	if (c->dead)
		ctl_paired(c, reason(-2));
	explicit_bzero(s, sizeof(*s));
	free(s);
}

static void
fail(struct conn *c, uint8_t code, int tell)
{
	if (tell)
		smp_send(c, FAILED, &code, 1);
	if (c->smp) {
		ctl_paired(c, reason(code));
		smp_free(c);
	}
}

static struct smp *
smp_new(struct conn *c, int init)
{
	struct smp *s = calloc(1, sizeof(*s));

	if (s == NULL)
		btd_restart("out of memory");
	s->c = c;
	s->init = init;
	c->smp = s;
	timer_set(smp_timeout, c, 30000);
	return s;
}

/* our side of a pairing request or response */
static void
features(struct conn *c, uint8_t *f)
{
	int person = ctl_agent(c);

	f[1] = person ? 4 : 3;		/* keyboard and display, or nothing */
	f[2] = 0;			/* no out-of-band data */
	f[3] = (uint8_t)(smp_auth | (person ? AUTH_MITM : 0));
	f[4] = 16;
}

int
smp_pair(struct conn *c)
{
	struct smp *s;

	if (c->smp != NULL)
		return -1;
	s = smp_new(c, 1);
	s->preq[0] = PAIR_REQ;
	features(c, s->preq);
	s->preq[5] = 0;
	s->preq[6] = KEY_ENC | KEY_ID;
	s->expect = PAIR_RSP;
	l2cap_send(c, CID_SMP, s->preq, 7);
	return 0;
}

/* how the two sides make sure of each other, from their abilities */
static void
choose(struct smp *s)
{
	const uint8_t *peer = s->init ? s->pres : s->preq;
	int me = (s->init ? s->preq : s->pres)[1], io = peer[1];

	s->sc = s->preq[3] & s->pres[3] & AUTH_SC;
	if (!((s->preq[3] | s->pres[3]) & AUTH_MITM) || me == 3 || io == 3)
		s->how = JUST_WORKS;
	else if (io == 2)
		s->how = PEER_ENTERS;
	else if (io == 0)
		s->how = WE_ENTER;
	else if (s->sc)
		s->how = COMPARE;
	else if (io == 1)
		s->how = WE_ENTER;
	else
		s->how = s->init ? PEER_ENTERS : WE_ENTER;
}

static void
addr7(uint8_t out[7], uint8_t type, const bdaddr_t *a)
{
	memcpy(out, a->b, 6);
	out[6] = type;
}

static void
set_passkey(struct smp *s, uint32_t v)
{
	s->passkey = v;
	s->have_answer = 1;
	memset(s->tk, 0, sizeof(s->tk));
	s->tk[0] = (uint8_t)v;
	s->tk[1] = (uint8_t)(v >> 8);
	s->tk[2] = (uint8_t)(v >> 16);
}

/* the byte a passkey round commits to */
static uint8_t
key_bit(struct smp *s)
{
	return s->how == PEER_ENTERS || s->how == WE_ENTER ?
	    (uint8_t)(0x80 | (s->passkey >> s->round & 1)) : 0;
}

static void
send_confirm(struct smp *s)
{
	struct conn *c = s->c;
	uint8_t v[16];

	arc4random_buf(s->rnd, 16);
	if (s->sc)
		smp_f4(s->pub, s->peer, s->rnd, key_bit(s), v);
	else if (s->init)
		smp_c1(s->tk, s->rnd, s->preq, s->pres, c->own_type, &c->own,
		    c->type, &c->addr, v);
	else
		smp_c1(s->tk, s->rnd, s->preq, s->pres, c->type, &c->addr,
		    c->own_type, &c->own, v);
	smp_send(c, CONFIRM, v, 16);
}

/* does the peer's random number match what it committed to? */
static int
confirm_ok(struct smp *s)
{
	struct conn *c = s->c;
	uint8_t v[16];

	if (s->sc)
		smp_f4(s->peer, s->pub, s->prnd, key_bit(s), v);
	else if (s->init)
		smp_c1(s->tk, s->prnd, s->preq, s->pres, c->own_type, &c->own,
		    c->type, &c->addr, v);
	else
		smp_c1(s->tk, s->prnd, s->preq, s->pres, c->type, &c->addr,
		    c->own_type, &c->own, v);
	return same(v, s->pconf, 16);
}

/* begin the exchange of random numbers, once a needed passkey is there */
static void
first_step(struct smp *s)
{
	int pass = s->how == PEER_ENTERS || s->how == WE_ENTER;

	if (pass && !s->have_answer)
		return;
	if (s->init) {
		if (!s->sc || pass) {
			send_confirm(s);
			s->expect = CONFIRM;
		} else
			s->expect = CONFIRM;	/* it commits first */
	} else if (s->have_pconf) {
		send_confirm(s);
		s->expect = RANDOM;
	} else if (s->sc && !pass) {
		send_confirm(s);
		s->expect = RANDOM;
	} else
		s->expect = CONFIRM;
}

/* features are known, and with SC the public keys: involve the person */
static void
ask(struct smp *s)
{
	switch (s->how) {
	case PEER_ENTERS:
		set_passkey(s, arc4random_uniform(1000000));
		ctl_ask(s->c, ASK_SHOW, s->passkey);
		break;
	case WE_ENTER:
		ctl_ask(s->c, ASK_ENTER, 0);
		break;
	default:
		break;
	}
}

static void
make_ltk(struct smp *s)
{
	struct conn *c = s->c;
	uint8_t us[7], it[7];

	addr7(us, c->own_type, &c->own);
	addr7(it, c->type, &c->addr);
	if (s->init)
		smp_f5(s->dh, s->rnd, s->prnd, us, it, s->mackey, s->ltk);
	else
		smp_f5(s->dh, s->prnd, s->rnd, it, us, s->mackey, s->ltk);
}

static void
send_check(struct smp *s)
{
	struct conn *c = s->c;
	const uint8_t *io = s->init ? s->preq + 1 : s->pres + 1;
	uint8_t us[7], it[7], v[16];

	addr7(us, c->own_type, &c->own);
	addr7(it, c->type, &c->addr);
	smp_f6(s->mackey, s->rnd, s->prnd, s->tk, io, us, it, v);
	smp_send(c, DHKEY_CHECK, v, 16);
}

static int
check_ok(struct smp *s)
{
	struct conn *c = s->c;
	const uint8_t *io = s->init ? s->pres + 1 : s->preq + 1;
	uint8_t us[7], it[7], v[16];

	addr7(us, c->own_type, &c->own);
	addr7(it, c->type, &c->addr);
	smp_f6(s->mackey, s->prnd, s->rnd, s->tk, io, it, us, v);
	return same(v, s->pcheck, 16);
}

/* both random numbers known, a comparison confirmed: check each other */
static void
second_step(struct smp *s)
{
	if (s->how == COMPARE && !s->have_answer)
		return;
	if (s->init) {
		send_check(s);
		s->expect = DHKEY_CHECK;
	} else if (s->have_check) {
		if (!check_ok(s)) {
			fail(s->c, E_DHKEY, 1);
			return;
		}
		send_check(s);
		s->expect = 0;		/* now it encrypts */
	} else
		s->expect = DHKEY_CHECK;
}

void
smp_answer(struct conn *c, int yes, uint32_t number)
{
	struct smp *s = c->smp;

	if (s == NULL || s->have_answer ||
	    (s->how != COMPARE && s->how != WE_ENTER))
		return;
	if (!yes) {
		fail(c, s->how == COMPARE ? E_NUMERIC : E_PASSKEY, 1);
		return;
	}
	timer_set(smp_timeout, c, 30000);
	if (s->how == WE_ENTER) {
		set_passkey(s, number % 1000000);
		first_step(s);
	} else {
		s->have_answer = 1;
		second_step(s);
	}
}

static void
finish(struct smp *s)
{
	struct conn *c = s->c;
	struct bond *b;
	uint8_t type = s->got_addr ? s->id_type : c->type;
	bdaddr_t a = s->got_addr ? s->id_addr : c->addr;

	if ((b = bond_add(type, &a)) == NULL)
		btd_restart("out of memory");
	b->sc = s->sc != 0;
	b->mitm = s->how != JUST_WORKS;
	if (s->sc) {
		memcpy(b->ltk, s->ltk, 16);
		memset(b->rand, 0, 8);
		b->ediv = 0;
		b->have_ltk = 1;
	} else {
		memcpy(b->ltk, s->nb_ltk, 16);
		memcpy(b->rand, s->nb_rand, 8);
		b->ediv = s->nb_ediv;
		b->have_ltk = s->got_ltk != 0;
	}
	b->have_irk = s->got_irk != 0;
	memcpy(b->irk, s->nb_irk, 16);
	c->bond = b;
	c->mitm = b->mitm;
	store_save();
	ctl_paired(c, NULL);
	smp_free(c);
	if (c->central)
		hog_start(c);
}

/* the link runs on the new key: hand out ours, wait for the peer's */
static void
share_keys(struct smp *s)
{
	uint8_t from_init = s->pres[5], from_resp = s->pres[6], b[10];

	if (s->sc) {
		from_init &= (uint8_t)~KEY_ENC;
		from_resp &= (uint8_t)~KEY_ENC;
	}
	s->want = s->init ? from_resp & 3 : from_init & 3;
	/* only an old-style key as peripheral; we never ask to send more */
	if (!s->init && (from_resp & KEY_ENC)) {
		arc4random_buf(s->nb_ltk, 16);
		arc4random_buf(s->nb_rand, 8);
		s->nb_ediv = (uint16_t)arc4random();
		s->got_ltk = 1;
		smp_send(s->c, ENC_INFO, s->nb_ltk, 16);
		put16(b, s->nb_ediv);
		memcpy(b + 2, s->nb_rand, 8);
		smp_send(s->c, CENTRAL_ID, b, 10);
	}
	s->expect = s->want & KEY_ENC ? ENC_INFO : ID_INFO;
	if (s->want == 0)
		finish(s);
}

void
smp_encrypted(struct conn *c, int ok)
{
	struct smp *s = c->smp;

	if (s->keyed)
		return;
	if (!ok) {
		ctl_paired(c, reason(-3));
		smp_free(c);
		conn_close(c, 0x05);
		return;
	}
	if (s->expect != 0) {		/* encrypted, but not by this pairing */
		return;
	}
	s->keyed = 1;
	share_keys(s);
}

/* we are the peripheral, and the central starts encryption */
void
smp_ltk_request(struct conn *c, const uint8_t rnd[8], uint16_t ediv)
{
	const uint8_t *key = NULL;
	struct smp *s = c->smp;
	struct bond *bo = c->bond;
	uint8_t b[18];

	if (s != NULL && !s->init && s->expect == 0 && ediv == 0)
		key = s->ltk;
	else if (s == NULL && bo && bo->have_ltk && bo->ediv == ediv &&
	    !memcmp(bo->rand, rnd, 8))
		key = bo->ltk;
	put16(b, c->handle);
	if (key == NULL) {
		hci_post(HCI_OP(8, 0x1b), b, 2, NULL, NULL);
		return;
	}
	memcpy(b + 2, key, 16);
	hci_post(HCI_OP(8, 0x1a), b, 18, NULL, NULL);
	explicit_bzero(b, sizeof(b));
}

static void
got_request(struct conn *c, const uint8_t *p)
{
	struct smp *s;

	if (c->central || c->smp != NULL) {
		fail(c, E_UNSPEC, 1);
		return;
	}
	if (!ctl_agent(c)) {		/* only while someone is watching */
		fail(c, E_NOPAIR, 1);
		return;
	}
	s = smp_new(c, 0);
	memcpy(s->preq, p, 7);
	s->pres[0] = PAIR_RSP;
	features(c, s->pres);
	s->pres[5] = p[5] & KEY_ID;
	s->pres[6] = p[6] & KEY_ENC;
	if (p[4] < 16) {
		fail(c, E_KEYSIZE, 1);
		return;
	}
	choose(s);
	if (s->how == JUST_WORKS) {	/* we let nobody in unseen */
		fail(c, E_AUTH, 1);
		return;
	}
	l2cap_send(c, CID_SMP, s->pres, 7);
	s->expect = s->sc ? PUBLIC_KEY : CONFIRM;
	if (!s->sc)
		ask(s);
}

static void
got_response(struct smp *s, const uint8_t *p)
{
	memcpy(s->pres, p, 7);
	if (p[4] < 16) {
		fail(s->c, E_KEYSIZE, 1);
		return;
	}
	if ((p[5] & ~s->preq[5]) || (p[6] & ~s->preq[6])) {
		fail(s->c, E_PARAM, 1);
		return;
	}
	choose(s);
	if (s->sc) {
		if (p256_newkey(s->priv, s->pub) < 0) {
			fail(s->c, E_UNSPEC, 1);
			return;
		}
		smp_send(s->c, PUBLIC_KEY, s->pub, 64);
		s->expect = PUBLIC_KEY;
		return;
	}
	s->expect = CONFIRM;
	ask(s);
	first_step(s);
}

static void
got_key(struct smp *s, const uint8_t *p)
{
	memcpy(s->peer, p, 64);
	if (!s->init && p256_newkey(s->priv, s->pub) < 0) {
		fail(s->c, E_UNSPEC, 1);
		return;
	}
	/* our own key sent back would let a stranger answer for us */
	if (!memcmp(s->peer, s->pub, 32) ||
	    p256_dh(s->priv, s->peer, s->dh) < 0) {
		fail(s->c, E_DHKEY, 1);
		return;
	}
	if (!s->init)
		smp_send(s->c, PUBLIC_KEY, s->pub, 64);
	s->expect = CONFIRM;
	ask(s);
	first_step(s);
}

static void
got_confirm(struct smp *s, const uint8_t *p)
{
	memcpy(s->pconf, p, 16);
	s->have_pconf = 1;
	if (s->init) {
		if (s->sc && s->how != PEER_ENTERS && s->how != WE_ENTER)
			arc4random_buf(s->rnd, 16);
		smp_send(s->c, RANDOM, s->rnd, 16);
		s->expect = RANDOM;
	} else
		first_step(s);		/* may wait for the person */
}

static void
got_random(struct smp *s, const uint8_t *p)
{
	struct conn *c = s->c;
	int pass = s->how == PEER_ENTERS || s->how == WE_ENTER;
	static const uint8_t zero[8];

	memcpy(s->prnd, p, 16);
	if ((s->have_pconf || !s->sc) && !confirm_ok(s)) {
		fail(c, E_CONFIRM, 1);
		return;
	}
	if (!s->init)
		smp_send(c, RANDOM, s->rnd, 16);
	if (!s->sc) {
		if (s->init) {
			smp_s1(s->tk, s->prnd, s->rnd, s->ltk);
			s->expect = 0;
			conn_encrypt(c, s->ltk, 0, zero);
		} else {
			smp_s1(s->tk, s->rnd, s->prnd, s->ltk);
			s->expect = 0;
		}
		return;
	}
	if (pass && ++s->round < 20) {
		s->have_pconf = 0;
		if (s->init)
			send_confirm(s);
		s->expect = CONFIRM;
		return;
	}
	make_ltk(s);
	if (s->how == COMPARE) {
		uint32_t v = s->init ?
		    smp_g2(s->pub, s->peer, s->rnd, s->prnd) :
		    smp_g2(s->peer, s->pub, s->prnd, s->rnd);

		s->expect = s->init ? 0xff : DHKEY_CHECK;
		ctl_ask(c, ASK_COMPARE, v);
		return;
	}
	second_step(s);
}

static void
got_check(struct smp *s, const uint8_t *p)
{
	static const uint8_t zero[8];

	memcpy(s->pcheck, p, 16);
	s->have_check = 1;
	if (!s->init) {
		s->expect = 0xff;	/* maybe the person first */
		second_step(s);
		return;
	}
	if (!check_ok(s)) {
		fail(s->c, E_DHKEY, 1);
		return;
	}
	s->expect = 0;
	conn_encrypt(s->c, s->ltk, 0, zero);
}

static void
got_shared(struct smp *s, const uint8_t *p)
{
	switch (p[0]) {
	case ENC_INFO:
		memcpy(s->nb_ltk, p + 1, 16);
		s->expect = CENTRAL_ID;
		return;
	case CENTRAL_ID:
		s->nb_ediv = get16(p + 1);
		memcpy(s->nb_rand, p + 3, 8);
		s->got_ltk = 1;
		s->want &= (uint8_t)~KEY_ENC;
		s->expect = ID_INFO;
		break;
	case ID_INFO:
		memcpy(s->nb_irk, p + 1, 16);
		s->got_irk = !same(s->nb_irk, (const uint8_t[16]){ 0 }, 16);
		s->expect = ID_ADDR;
		return;
	case ID_ADDR:
		s->id_type = p[1] & 1;
		memcpy(s->id_addr.b, p + 2, 6);
		s->got_addr = memcmp(s->id_addr.b, "\0\0\0\0\0\0", 6) != 0;
		s->want &= (uint8_t)~KEY_ID;
		break;
	}
	if (s->want == 0)
		finish(s);
}

void
smp_input(struct conn *c, const uint8_t *p, size_t n)
{
	static const uint8_t size[] = { 0, 7, 7, 17, 17, 2, 17, 11, 17, 8, 17,
	    2, 65, 17 };
	struct smp *s = c->smp;

	if (n < 1 || p[0] == 0 || p[0] >= sizeof(size)) {
		fail(c, E_CMD, 1);
		return;
	}
	if (n != size[p[0]]) {
		fail(c, E_PARAM, 1);
		return;
	}
	switch (p[0]) {
	case FAILED:
		if (s)
			fail(c, p[1], 0);
		return;
	case PAIR_REQ:
		got_request(c, p);
		return;
	case SEC_REQ:
		/* the peripheral wants encryption; connecting starts it for
		 * paired devices, and a person starts pairing */
		if (c->central && s == NULL && c->bond == NULL)
			smp_send(c, FAILED, &(uint8_t){ E_NOPAIR }, 1);
		return;
	case SIGN_INFO:
		return;
	}
	if (s == NULL || p[0] != s->expect ||
	    (p[0] >= ENC_INFO && p[0] <= ID_ADDR && !s->keyed)) {
		if (s)
			fail(c, E_UNSPEC, 1);
		return;
	}
	timer_set(smp_timeout, c, 30000);
	switch (p[0]) {
	case PAIR_RSP: got_response(s, p); break;
	case PUBLIC_KEY: got_key(s, p + 1); break;
	case CONFIRM: got_confirm(s, p + 1); break;
	case RANDOM: got_random(s, p + 1); break;
	case DHKEY_CHECK: got_check(s, p + 1); break;
	default: got_shared(s, p); break;
	}
}
