#ifndef _SYS_MSGBUF_H_
#define _SYS_MSGBUF_H_
#include <sys/types.h>
void	msgbuf_putc(int);
void	msgbuf_persist(paddr_t, size_t);	/* switch to ramoops region */
size_t	msgbuf_read(char *, size_t, size_t);	/* offset, for dmesg */
size_t	msgbuf_len(void);
#endif
