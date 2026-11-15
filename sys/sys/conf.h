#ifndef _SYS_CONF_H_
#define _SYS_CONF_H_
#include <sys/param.h>
struct proc;
struct uio;
struct tty;

struct cdevsw {
	const char *d_name;
	int	(*d_open)(dev_t, int flags, struct proc *);
	int	(*d_close)(dev_t, int flags, struct proc *);
	int	(*d_read)(dev_t, struct uio *, int ioflag);
	int	(*d_write)(dev_t, struct uio *, int ioflag);
	int	(*d_ioctl)(dev_t, u_long, void *, int fflag, struct proc *);
	int	(*d_poll)(dev_t, int events, struct proc *);
	struct tty *(*d_tty)(dev_t);
};

#define NCDEV		16
#define CDEV_CONS	0	/* /dev/console, /dev/ttyS0 */
#define CDEV_CTTY	1	/* /dev/tty */
#define CDEV_MEM	2	/* minor 2 null, 12 zero */
#define CDEV_RANDOM	3
#define CDEV_MMC	4	/* raw eMMC (later) */

extern const struct cdevsw *cdevsw[NCDEV];
void	cdev_register(int major, const struct cdevsw *);
void	devfs_populate(void);
#endif
