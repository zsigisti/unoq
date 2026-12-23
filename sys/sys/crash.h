#ifndef _SYS_CRASH_H_
#define _SYS_CRASH_H_
struct uio;
int	crash_write(struct uio *);
void	crash_dump(void);
#endif
