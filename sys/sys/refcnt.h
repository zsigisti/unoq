#ifndef _SYS_REFCNT_H_
#define _SYS_REFCNT_H_
#include <sys/types.h>

struct refcnt {
	unsigned int	r_refs;
	int		r_traceidx;
};

#define REFCNT_INITIALIZER()		{ .r_refs = 1, .r_traceidx = 0 }

#define DT_REFCNT_IDX_ETHMULTI	1
#define DT_REFCNT_IDX_IFADDR	2
#define DT_REFCNT_IDX_IFMADDR	3
#define DT_REFCNT_IDX_INPCB	4
#define DT_REFCNT_IDX_RTENTRY	5
#define DT_REFCNT_IDX_SOCKET	6

void		refcnt_init(struct refcnt *);
void		refcnt_init_trace(struct refcnt *, int);
void		refcnt_take(struct refcnt *);
int		refcnt_rele(struct refcnt *);
void		refcnt_rele_wake(struct refcnt *);
void		refcnt_finalize(struct refcnt *, const char *);
int		refcnt_shared(struct refcnt *);
unsigned int	refcnt_read(const struct refcnt *);
#endif
