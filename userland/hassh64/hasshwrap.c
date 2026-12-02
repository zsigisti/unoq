/*
 * hasshwrap — shared-library wrapper around the header-only hassh64,
 * for the Python counterpart in tests/net/rawlink.py (ctypes).
 * Build (host only):
 *   cc -O3 -march=native -shared -fPIC -I userland/hassh64 \
 *      -o obj/host/libhasshwrap.so userland/hassh64/hasshwrap.c
 *
 * The hassh64_state is ~4.8 KiB and opaque; callers allocate a buffer
 * of at least HW_STATE_SIZE bytes and pass it to every call.
 */
#include <stdint.h>
#include <stddef.h>
#include "hassh.h"

#define HW_STATE_SIZE 8192	/* sizeof(hassh64_state) is ~4.8 KiB */

void
hw_init(void *st, uint64_t seed)
{
	hassh64_init((hassh64_state *)st, seed);
}

void
hw_update(void *st, const void *data, size_t n)
{
	hassh64_update((hassh64_state *)st, data, n);
}

uint64_t
hw_digest(const void *st)
{
	return hassh64_digest((const hassh64_state *)st);
}

uint64_t
hw_hash(const void *data, size_t n, uint64_t seed)
{
	return hassh64(data, n, seed);
}
