#ifndef _SYS_MALLOC_H_
#define _SYS_MALLOC_H_
#include <sys/types.h>
#define M_WAITOK	0x0001
#define M_NOWAIT	0x0002
#define M_ZERO		0x0008
#define M_DEVBUF	2
#define M_TEMP		127
void	*malloc(size_t, int, int);
void	free(void *, int, size_t);
void	*mallocarray(size_t, size_t, int, int);
void	malloc_init(void);
#endif
