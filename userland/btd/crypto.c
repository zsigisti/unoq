/*
 * btd: the cryptographic functions of the Security Manager (Core spec, vol 3
 * part H, 2.2).  Values come in and go out least significant byte first, as
 * they are sent.  MIT license, see LICENSE.
 */
#include <stdlib.h>
#include <string.h>
#include <openssl/aes.h>
#include <openssl/bn.h>
#include <openssl/cmac.h>
#include <openssl/crypto.h>
#include <openssl/ec.h>
#include <openssl/ecdh.h>
#include <openssl/evp.h>
#include <openssl/obj_mac.h>
#include "btd.h"

static void
swap(uint8_t *dst, const uint8_t *src, size_t n)
{
	for (size_t i = 0; i < n; i++)
		dst[i] = src[n - 1 - i];
}

int
same(const void *a, const void *b, size_t n)
{
	return CRYPTO_memcmp(a, b, n) == 0;
}

/* these cannot fail but for lack of memory */
static void
must(int ok)
{
	if (!ok) {
		blog("crypto: out of memory");
		abort();
	}
}

void
smp_e(const uint8_t key[16], const uint8_t in[16], uint8_t out[16])
{
	uint8_t k[16], x[16], y[16];
	AES_KEY ak;

	swap(k, key, 16);
	swap(x, in, 16);
	AES_set_encrypt_key(k, 128, &ak);
	AES_encrypt(x, y, &ak);
	swap(out, y, 16);
	explicit_bzero(k, sizeof(k));
	explicit_bzero(&ak, sizeof(ak));
}

/* key, message and result most significant byte first */
static void
cmac(const uint8_t key[16], const uint8_t *m, size_t n, uint8_t out[16])
{
	CMAC_CTX *c = CMAC_CTX_new();
	size_t len;

	must(c != NULL && CMAC_Init(c, key, 16, EVP_aes_128_cbc(), NULL) &&
	    CMAC_Update(c, m, n) && CMAC_Final(c, out, &len));
	CMAC_CTX_free(c);
}

void
smp_ah(const uint8_t irk[16], const uint8_t r[3], uint8_t hash[3])
{
	uint8_t in[16] = { r[0], r[1], r[2] }, out[16];

	smp_e(irk, in, out);
	memcpy(hash, out, 3);
}

void
smp_c1(const uint8_t k[16], const uint8_t r[16], const uint8_t preq[7],
    const uint8_t pres[7], uint8_t iat, const bdaddr_t *ia, uint8_t rat,
    const bdaddr_t *ra, uint8_t out[16])
{
	uint8_t p1[16], p2[16] = { 0 };

	p1[0] = iat;
	p1[1] = rat;
	memcpy(p1 + 2, preq, 7);
	memcpy(p1 + 9, pres, 7);
	memcpy(p2, ra->b, 6);
	memcpy(p2 + 6, ia->b, 6);
	for (int i = 0; i < 16; i++)
		p1[i] ^= r[i];
	smp_e(k, p1, out);
	for (int i = 0; i < 16; i++)
		p2[i] ^= out[i];
	smp_e(k, p2, out);
}

void
smp_s1(const uint8_t k[16], const uint8_t r1[16], const uint8_t r2[16],
    uint8_t out[16])
{
	uint8_t r[16];

	memcpy(r, r2, 8);
	memcpy(r + 8, r1, 8);
	smp_e(k, r, out);
}

void
smp_f4(const uint8_t u[32], const uint8_t v[32], const uint8_t x[16],
    uint8_t z, uint8_t out[16])
{
	uint8_t k[16], m[65], o[16];

	swap(k, x, 16);
	swap(m, u, 32);
	swap(m + 32, v, 32);
	m[64] = z;
	cmac(k, m, sizeof(m), o);
	swap(out, o, 16);
}

void
smp_f5(const uint8_t w[32], const uint8_t n1[16], const uint8_t n2[16],
    const uint8_t a1[7], const uint8_t a2[7], uint8_t mackey[16],
    uint8_t ltk[16])
{
	static const uint8_t salt[16] = { 0x6c, 0x88, 0x83, 0x91, 0xaa, 0xf5,
	    0xa5, 0x38, 0x60, 0x37, 0x0b, 0xdb, 0x5a, 0x60, 0x83, 0xbe };
	uint8_t t[16], b[32], m[53], o[16];

	swap(b, w, 32);
	cmac(salt, b, 32, t);
	memcpy(m + 1, "btle", 4);
	swap(m + 5, n1, 16);
	swap(m + 21, n2, 16);
	swap(m + 37, a1, 7);
	swap(m + 44, a2, 7);
	m[51] = 1;
	m[52] = 0;			/* 256 bits */
	m[0] = 0;
	cmac(t, m, sizeof(m), o);
	swap(mackey, o, 16);
	m[0] = 1;
	cmac(t, m, sizeof(m), o);
	swap(ltk, o, 16);
	explicit_bzero(t, sizeof(t));
	explicit_bzero(b, sizeof(b));
	explicit_bzero(o, sizeof(o));
}

void
smp_f6(const uint8_t w[16], const uint8_t n1[16], const uint8_t n2[16],
    const uint8_t r[16], const uint8_t io[3], const uint8_t a1[7],
    const uint8_t a2[7], uint8_t out[16])
{
	uint8_t k[16], m[65], o[16];

	swap(k, w, 16);
	swap(m, n1, 16);
	swap(m + 16, n2, 16);
	swap(m + 32, r, 16);
	swap(m + 48, io, 3);
	swap(m + 51, a1, 7);
	swap(m + 58, a2, 7);
	cmac(k, m, sizeof(m), o);
	swap(out, o, 16);
}

uint32_t
smp_g2(const uint8_t u[32], const uint8_t v[32], const uint8_t x[16],
    const uint8_t y[16])
{
	uint8_t k[16], m[80], o[16];

	swap(k, x, 16);
	swap(m, u, 32);
	swap(m + 32, v, 32);
	swap(m + 64, y, 16);
	cmac(k, m, sizeof(m), o);
	return ((uint32_t)o[12] << 24 | (uint32_t)o[13] << 16 |
	    (uint32_t)o[14] << 8 | o[15]) % 1000000;
}

/* the public key x || y for a private key */
int
p256_pub(const uint8_t priv[32], uint8_t pub[64])
{
	EC_KEY *k = EC_KEY_new_by_curve_name(NID_X9_62_prime256v1);
	const EC_GROUP *g;
	EC_POINT *q;
	uint8_t be[32], pt[65];
	BIGNUM *d;
	int ok;

	must(k != NULL);
	g = EC_KEY_get0_group(k);
	q = EC_POINT_new(g);
	swap(be, priv, 32);
	d = BN_bin2bn(be, 32, NULL);
	must(q != NULL && d != NULL);
	ok = EC_POINT_mul(g, q, d, NULL, NULL, NULL) &&
	    EC_POINT_point2oct(g, q, POINT_CONVERSION_UNCOMPRESSED, pt,
	    sizeof(pt), NULL) == sizeof(pt);
	if (ok) {
		swap(pub, pt + 1, 32);
		swap(pub + 32, pt + 33, 32);
	}
	BN_clear_free(d);
	EC_POINT_free(q);
	EC_KEY_free(k);
	explicit_bzero(be, sizeof(be));
	return ok ? 0 : -1;
}

int
p256_newkey(uint8_t priv[32], uint8_t pub[64])
{
	EC_KEY *k = EC_KEY_new_by_curve_name(NID_X9_62_prime256v1);
	uint8_t be[32] = { 0 };
	const BIGNUM *d;
	int n;

	must(k != NULL && EC_KEY_generate_key(k));
	d = EC_KEY_get0_private_key(k);
	n = BN_num_bytes(d);
	BN_bn2bin(d, be + 32 - n);
	swap(priv, be, 32);
	explicit_bzero(be, sizeof(be));
	EC_KEY_free(k);
	return p256_pub(priv, pub);
}

/* the shared secret; -1 if the peer's key is not a point on the curve */
int
p256_dh(const uint8_t priv[32], const uint8_t pub[64], uint8_t out[32])
{
	EC_KEY *k = EC_KEY_new_by_curve_name(NID_X9_62_prime256v1);
	uint8_t be[32], pt[65], x[32];
	const EC_GROUP *g;
	EC_POINT *q;
	BIGNUM *d;
	int ok;

	must(k != NULL);
	g = EC_KEY_get0_group(k);
	q = EC_POINT_new(g);
	swap(be, priv, 32);
	d = BN_bin2bn(be, 32, NULL);
	must(q != NULL && d != NULL);
	pt[0] = 4;
	swap(pt + 1, pub, 32);
	swap(pt + 33, pub + 32, 32);
	ok = EC_POINT_oct2point(g, q, pt, sizeof(pt), NULL) &&
	    EC_POINT_is_on_curve(g, q, NULL) == 1 &&
	    !EC_POINT_is_at_infinity(g, q) &&
	    EC_KEY_set_private_key(k, d) &&
	    ECDH_compute_key(x, 32, q, k, NULL) == 32;
	if (ok)
		swap(out, x, 32);
	BN_clear_free(d);
	EC_POINT_free(q);
	EC_KEY_free(k);
	explicit_bzero(be, sizeof(be));
	explicit_bzero(x, sizeof(x));
	return ok ? 0 : -1;
}
