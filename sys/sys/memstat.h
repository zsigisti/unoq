#ifndef _SYS_MEMSTAT_H_
#define _SYS_MEMSTAT_H_
/*
 * unoq kernel memory report (kern_memstat.c, kmemstat(8)).
 * sysctl { CTL_KERN, KERN_UNOQ_MEMSTAT, flags } returns it as text.
 */
#define KERN_UNOQ_MEMSTAT	200	/* outside OpenBSD's KERN_ range */

#define MEMSTAT_SITES		0x1	/* malloc call sites with live objects */
#define MEMSTAT_ALLSITES	0x2	/* ... and those with none left */
#define MEMSTAT_DRAIN		0x4	/* root: write and drop the buffer
					   cache first (leak soaks) */

#ifdef _KERNEL
#include <sys/types.h>
size_t	memstat_report(char *, size_t, int);
void	memstat_start(void);
#endif
#endif
