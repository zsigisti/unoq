/* Minimal kernel/loader base types. */
#ifndef _SYS_TYPES_H_
#define _SYS_TYPES_H_

typedef __INT8_TYPE__		int8_t;
typedef __INT16_TYPE__		int16_t;
typedef __INT32_TYPE__		int32_t;
typedef __INT64_TYPE__		int64_t;
typedef __UINT8_TYPE__		uint8_t;
typedef __UINT16_TYPE__		uint16_t;
typedef __UINT32_TYPE__		uint32_t;
typedef __UINT64_TYPE__		uint64_t;
typedef __UINTPTR_TYPE__	uintptr_t;
typedef __INTPTR_TYPE__		intptr_t;
typedef __SIZE_TYPE__		size_t;
typedef __INT64_TYPE__		ssize_t;
typedef __INT64_TYPE__		off_t;
typedef uint64_t		paddr_t;
typedef uint64_t		vaddr_t;
typedef uint64_t		psize_t;
typedef uint64_t		vsize_t;
typedef int32_t			pid_t;
typedef uint32_t		uid_t;
typedef uint32_t		gid_t;
typedef uint32_t		mode_t;
typedef int64_t			time_t;
typedef uint64_t		dev_t;
typedef uint64_t		ino_t;
typedef uint32_t		nlink_t;
typedef unsigned char		u_char;
typedef unsigned short		u_short;
typedef unsigned int		u_int;
typedef unsigned long		u_long;
typedef _Bool			bool;
#define true	1
#define false	0

#ifndef NULL
#define NULL	((void *)0)
#endif

#define nitems(a)	(sizeof(a) / sizeof((a)[0]))
#define roundup(x, y)	((((x) + ((y) - 1)) / (y)) * (y))
#define rounddown(x, y)	(((x) / (y)) * (y))
#define howmany(x, y)	(((x) + ((y) - 1)) / (y))
#define MIN(a, b)	((a) < (b) ? (a) : (b))
#define MAX(a, b)	((a) > (b) ? (a) : (b))
#define offsetof(t, m)	__builtin_offsetof(t, m)

#endif
