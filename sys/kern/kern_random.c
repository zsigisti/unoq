/*
 * Kernel random numbers: ChaCha20 keystream (DJB's public-domain
 * chacha_private.h), rekeyed from its own output.  Seeded from the
 * device tree (rng-seed / kaslr-seed), counter jitter, and anything
 * written to /dev/random.
 */
#include <sys/systm.h>
#include <sys/lock.h>
#include <machine/cpufunc.h>
#include <dev/ofw/openfirm.h>

#define KEYSTREAM_ONLY
#pragma clang diagnostic ignored "-Wunterminated-string-initialization"
#include "chacha_private.h"

#define KEYSZ	32
#define IVSZ	8
#define RSBUFSZ	(16 * 64)

static chacha_ctx	rs;
static u8		rsbuf[RSBUFSZ];
static size_t		rshave;
static struct spinlock	rnd_lock;
static u8		pool[KEYSZ + IVSZ];

static void
rs_rekey(const u8 *extra, size_t n)
{
	chacha_encrypt_bytes(&rs, rsbuf, rsbuf, RSBUFSZ);
	for (size_t i = 0; i < n; i++)
		rsbuf[i % (KEYSZ + IVSZ)] ^= extra[i];
	chacha_keysetup(&rs, rsbuf, KEYSZ * 8);
	chacha_ivsetup(&rs, rsbuf + KEYSZ);
	memset(rsbuf, 0, KEYSZ + IVSZ);
	rshave = RSBUFSZ - KEYSZ - IVSZ;
}

void
rnd_add_entropy(const void *p, size_t n)
{
	spin_lock(&rnd_lock);
	rs_rekey(p, n);
	spin_unlock(&rnd_lock);
}

void
random_init(void)
{
	uint64_t t;
	char seed[64];
	int chosen = OF_finddevice("/chosen"), n;

	for (int i = 0; i < KEYSZ + IVSZ; i++) {
		t = READ_SPECIALREG(cntvct_el0);
		pool[i] ^= (u8)(t ^ (t >> 8) ^ (t >> 17));
		for (volatile int j = 0; j < (int)(t & 63); j++)
			;
	}
	chacha_keysetup(&rs, pool, KEYSZ * 8);
	chacha_ivsetup(&rs, pool + KEYSZ);
	if (chosen != -1) {
		if ((n = OF_getprop(chosen, "rng-seed", seed, sizeof(seed))) > 0)
			rs_rekey((u8 *)seed, n);
		if ((n = OF_getprop(chosen, "kaslr-seed", seed, sizeof(seed))) > 0)
			rs_rekey((u8 *)seed, n);
	}
	rs_rekey(NULL, 0);
}

void
arc4random_buf(void *buf, size_t n)
{
	u8 *b = buf;

	spin_lock(&rnd_lock);
	while (n > 0) {
		if (rshave == 0)
			rs_rekey(pool, sizeof(pool));	/* tick + event mixes */
		size_t m = MIN(n, rshave);
		u8 *ks = rsbuf + RSBUFSZ - rshave;
		memcpy(b, ks, m);
		memset(ks, 0, m);
		b += m;
		n -= m;
		rshave -= m;
	}
	spin_unlock(&rnd_lock);
}

uint32_t
arc4random(void)
{
	uint32_t v;
	arc4random_buf(&v, sizeof(v));
	return v;
}

/*
 * Event entropy (network input batches: enqueue_randomness): mix the
 * value and the cycle counter into the seed pool, like the clock tick.
 * It used to rekey the whole generator (a ChaCha pass over 1 KiB with
 * interrupts off) for every received batch.  The pool reaches the
 * generator at the next rekey.
 */
void
rnd_mix(unsigned int v)
{
	static unsigned k;
	uint64_t t = READ_SPECIALREG(cntvct_el0);
	unsigned i = __atomic_fetch_add(&k, 4, __ATOMIC_RELAXED);

	pool[i % sizeof(pool)] ^= (u8)(v ^ t);
	pool[(i + 1) % sizeof(pool)] ^= (u8)(v >> 8);
	pool[(i + 2) % sizeof(pool)] ^= (u8)(v >> 16 ^ t >> 8);
	pool[(i + 3) % sizeof(pool)] ^= (u8)(v >> 24);
}

/* Mix interrupt timing in, cheaply, from the clock tick. */
void
rnd_tick(void)
{
	static unsigned k;
	uint64_t t = READ_SPECIALREG(cntvct_el0);
	pool[k++ % sizeof(pool)] ^= (u8)t;
}
