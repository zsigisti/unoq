/*
 * Kernel hashing: hassh64 (userland/hassh64/hassh.h, the same vendored
 * copy the userland uses) with a seed drawn at boot, so user-controlled
 * keys such as file names cannot be chosen to collide (hash flooding).
 *
 * The kernel is built with -mgeneral-regs-only, so hassh.h takes its
 * portable path: scalar up to 64 bytes, table-based AES above.  Kernel
 * keys (block addresses, inode numbers, names) are almost all short.
 */
#include <sys/systm.h>
#include <sys/hash.h>
#include "../../userland/hassh64/hassh.h"

static uint64_t	khash_seed;

void	arc4random_buf(void *, size_t);

void
khash_init(void)
{
	arc4random_buf(&khash_seed, sizeof(khash_seed));
}

uint64_t
khash(const void *key, size_t len)
{
	return hassh64(key, len, khash_seed);
}

/*
 * Fixed seed: for tables that are filled before khash_init() (the buffer
 * cache sees disk labels early) and whose keys users cannot pick freely.
 * A changing seed would move entries between buckets.
 */
#define KHASH_FIXED_SEED	0x243f6a8885a308d3ULL	/* pi */

uint64_t
khash2(uint64_t a, uint64_t b)
{
	uint64_t k[2] = { a, b };

	return hassh64(k, sizeof(k), KHASH_FIXED_SEED);
}
