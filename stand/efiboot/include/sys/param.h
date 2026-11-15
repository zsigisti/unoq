/* Loader-only base types (the EFI target is LLP64, so no OpenBSD headers). */
#ifndef _LOADER_PARAM_H_
#define _LOADER_PARAM_H_
typedef __INT8_TYPE__	int8_t;
typedef __INT16_TYPE__	int16_t;
typedef __INT32_TYPE__	int32_t;
typedef __INT64_TYPE__	int64_t;
typedef __UINT8_TYPE__	uint8_t;
typedef __UINT16_TYPE__	uint16_t;
typedef __UINT32_TYPE__	uint32_t;
typedef __UINT64_TYPE__	uint64_t;
typedef __UINTPTR_TYPE__ uintptr_t;
typedef __SIZE_TYPE__	size_t;
typedef uint64_t	paddr_t;
typedef uint64_t	vaddr_t;
#define NULL		((void *)0)
#define nitems(a)	(sizeof(a) / sizeof((a)[0]))
#define roundup(x, y)	((((x) + ((y) - 1)) / (y)) * (y))
#define howmany(x, y)	(((x) + ((y) - 1)) / (y))
#define offsetof(t, m)	__builtin_offsetof(t, m)
#endif
