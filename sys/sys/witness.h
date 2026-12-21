/* witness-lite lock-order checking: see sys/kern/subr_witness.c */
#ifndef _SYS_WITNESS_H_
#define _SYS_WITNESS_H_

/* 1 was the giant lock (docs/nogiant.md) */
#define WIT_VMLOCK	2
#define WIT_RWLOCK	3
#define WIT_MUTEX	4
#define WIT_SRWLOCK	5

#define WIT_HELD	16	/* classes a thread can hold at once */

extern int witness_on;

void	witness_init(void);
void	witness_selftest(void);
void	witness_acquire(int kind, const void *key, const char *name,
	    int trylock, void *site);
void	witness_release(int kind, const void *key);
void	witness_release_all(int kind, const void *key);

/* cheap when off: one load and a branch */
#define WITNESS_ACQ(kind, key, name, try)				\
	do { if (witness_on) witness_acquire((kind), (key), (name),	\
	    (try), __builtin_return_address(0)); } while (0)
#define WITNESS_REL(kind, key)						\
	do { if (witness_on) witness_release((kind), (key)); } while (0)
#define WITNESS_REL_ALL(kind, key)					\
	do { if (witness_on) witness_release_all((kind), (key)); } while (0)

#endif
