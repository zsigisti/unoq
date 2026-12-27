#ifndef _SYS_WAITSTAT_H_
#define _SYS_WAITSTAT_H_
/*
 * What threads lose by waiting: for a CPU after they were woken, and for
 * locks (sysctl kern.1006, waitstat(1)).  Counted since the start, in
 * nanoseconds; shared by the kernel and userland.
 */
#include <sys/types.h>

#define KERN_WAITSTAT	1006	/* sys/unoq_sysctl.h lists the others */

#define WS_SPIN		1	/* spin lock: ws_addr waited */
#define WS_MUTEX	2	/* mutex(9), which spins too */
#define WS_RWLOCK	3	/* rwlock(9): asleep, by the lock's name */
#define WS_SRWLOCK	4	/* srwlock(9), likewise */

struct waitsite {
	uint64_t	ws_addr;	/* kernel text; 0 for the last two */
	uint64_t	ws_count;	/* had to wait so often */
	uint64_t	ws_ns;		/* and so long in total */
	uint64_t	ws_max;		/* and at most so long at once */
	char		ws_name[20];
	uint32_t	ws_kind;	/* 0: end of the list */
};

#define WS_NHIST	24
#define WS_NSITE	192

struct waitinfo {
	uint64_t	wi_woken;	/* threads that got a CPU after waking */
	uint64_t	wi_ns;		/* waited for it in total */
	uint64_t	wi_max;
	uint64_t	wi_hist[WS_NHIST]; /* [i]: under 2^i us, the rest last */
	uint64_t	wi_lost;	/* waits there was no room to count for */
	struct waitsite	wi_site[WS_NSITE];
};

#ifdef _KERNEL
void	waitstat_lock(int kind, const void *key, uint64_t since);
void	waitstat_woken(uint64_t since, uint64_t now);
int	waitstat_get(struct waitinfo *);
#endif
#endif
