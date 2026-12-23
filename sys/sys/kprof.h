#ifndef _SYS_KPROF_H_
#define _SYS_KPROF_H_
#include <sys/types.h>
struct trapframe;
struct uio;
void	kprof_tick(struct trapframe *);
int	kprof_read(struct uio *);
int	kprof_write(struct uio *);
#endif
