#ifndef _SYS_PARAM_H_
#define _SYS_PARAM_H_
#include <sys/cdefs.h>
#include <sys/types.h>
#include <machine/pte.h>
typedef __uintptr_t	uintptr_t;
typedef __intptr_t	intptr_t;
#ifndef NULL
#define NULL	((void *)0)
#endif
#define NODEV	(dev_t)(-1)
#define true	1
#define false	0
#define nitems(a)	(sizeof(a) / sizeof((a)[0]))
#define roundup(x, y)	((((x) + ((y) - 1)) / (y)) * (y))
#define rounddown(x, y)	(((x) / (y)) * (y))
#define howmany(x, y)	(((x) + ((y) - 1)) / (y))
#define powerof2(x)	((((x) - 1) & (x)) == 0)
#define MIN(a, b)	((a) < (b) ? (a) : (b))
#define MAX(a, b)	((a) > (b) ? (a) : (b))
#define offsetof(t, m)	__builtin_offsetof(t, m)
#define MAXCPUS		8
#define MAXPATHLEN	1024
#define MAXCOMLEN	24
#define atop(x)		((x) >> PAGE_SHIFT)
#define ptoa(x)		((paddr_t)(x) << PAGE_SHIFT)
#define trunc_page(x)	((x) & ~PAGE_MASK)
#define round_page(x)	(((x) + PAGE_MASK) & ~PAGE_MASK)
#define likely(x)	__predict_true(x)
#define unlikely(x)	__predict_false(x)
#include <sys/errno.h>
static inline int min(int a, int b) { return a < b ? a : b; }
static inline unsigned long ulmin(unsigned long a, unsigned long b) { return a < b ? a : b; }
#endif
