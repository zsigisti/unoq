/* wave1-net: OpenBSD's <sys/kernel.h>, the clock globals */
#ifndef _SYS_KERNEL_H_
#define _SYS_KERNEL_H_
#include <sys/systm.h>
extern int tick;		/* usec per tick */
extern int tickfix, tickfixinterval;
extern long tickdelta;
extern int stathz, profhz;
extern const char hostname_buf[];
extern char hostname[];
extern int hostnamelen;
extern char domainname[];
extern int domainnamelen;
#endif
