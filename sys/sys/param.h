#ifndef _SYS_PARAM_H_
#define _SYS_PARAM_H_
#include <sys/cdefs.h>
#include <sys/types.h>
#include <machine/pte.h>
typedef uint8_t		u_int8_t;
typedef uint16_t	u_int16_t;
typedef uint32_t	u_int32_t;
typedef uint64_t	u_int64_t;
typedef uint64_t	u_quad_t;
typedef int64_t		quad_t;
typedef char		*caddr_t;
#define MAXCPUS		8
#define MAXPATHLEN	1024
#define MAXCOMLEN	24
#define NBBY		8
#define htobe32(x)	__builtin_bswap32(x)
#define betoh32(x)	__builtin_bswap32(x)
#define htobe64(x)	__builtin_bswap64(x)
#define betoh64(x)	__builtin_bswap64(x)
#define be32toh(x)	__builtin_bswap32(x)
#define be64toh(x)	__builtin_bswap64(x)
#define bemtoh32(p)	__builtin_bswap32(*(const uint32_t *)(p))
#define bemtoh64(p)	__builtin_bswap64(*(const uint64_t *)(p))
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
