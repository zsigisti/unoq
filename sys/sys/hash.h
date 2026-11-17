#ifndef _SYS_HASH_H_
#define _SYS_HASH_H_
/* seeded hassh64 for kernel hash tables (sys/kern/subr_hash.c) */
void		khash_init(void);
uint64_t	khash(const void *, size_t);		/* seeded at boot */
uint64_t	khash2(uint64_t, uint64_t);		/* fixed seed */
#endif
