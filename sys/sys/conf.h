#ifndef _SYS_CONF_H_
#define _SYS_CONF_H_
#include <sys/param.h>
struct proc;
struct uio;
struct tty;
struct knote;

struct cdevsw {
	const char *d_name;
	int	(*d_open)(dev_t, int flags, struct proc *);
	int	(*d_close)(dev_t, int flags, struct proc *);
	int	(*d_read)(dev_t, struct uio *, int ioflag);
	int	(*d_write)(dev_t, struct uio *, int ioflag);
	int	(*d_ioctl)(dev_t, u_long, void *, int fflag, struct proc *);
	int	(*d_poll)(dev_t, int events, struct proc *);
	struct tty *(*d_tty)(dev_t);
	/* kqueue; NULL: spec_kqfilter() falls back to polling d_poll */
	int	(*d_kqfilter)(dev_t, struct knote *);
};

/*
 * Cloning devices (OpenBSD's D_CLONE, spec_open_clone()): after
 * cdev_setclone(major), an open of the node gets a private vnode whose
 * minor is (unit << CLONE_SHIFT), unit >= 1.
 */
#define CLONE_SHIFT	8
#define CLONE_MAX	256	/* units per cloning major */
struct vnode;
void	cdev_setclone(int major);
int	spec_isclone(struct vnode *);
int	spec_open_clone(struct vnode *, int mode, struct proc *,
	    struct vnode **);

struct buf;
struct bdevsw {
	const char *d_name;
	int	(*d_open)(dev_t, int flags, struct proc *);
	int	(*d_close)(dev_t, int flags, struct proc *);
	void	(*d_strategy)(struct buf *);
	int	(*d_ioctl)(dev_t, u_long, void *, int fflag, struct proc *);
	int64_t	(*d_size)(dev_t);	/* DEV_BSIZE blocks */
	/* optional: buffers of adjacent blocks, one direction, as one I/O */
	void	(*d_strategyv)(struct buf **, int);
	/* optional: what was written is on stable storage (NODEV: all) */
	int	(*d_flush)(dev_t);
	/* optional: n DEV_BSIZE blocks whose contents nobody needs */
	int	(*d_discard)(dev_t, daddr_t, uint64_t n);
};
#define NBDEV		8
#define BDEV_DISK	0
extern const struct bdevsw *bdevsw[NBDEV];
void	bdev_register(int major, const struct bdevsw *);
const struct bdevsw *bdevsw_lookup(dev_t);

#define NCDEV		18
#define CDEV_CONS	0	/* /dev/console, /dev/ttyS0 */
#define CDEV_CTTY	1	/* /dev/tty */
#define CDEV_MEM	2	/* minor 2 null, 12 zero */
#define CDEV_RANDOM	3
#define CDEV_RDISK	4	/* raw disks (rvd0a, rsd0c, ...) */
#define CDEV_RTC	5	/* /dev/rtc: wall-clock offset of a read-only RTC */
#define CDEV_QCUART	6	/* /dev/ttyQ<n>: GENI UARTs (MCU link, Bluetooth) */
#define CDEV_GPIO	7	/* /dev/gpio0: TLMM pins (gpio(4)) */
#define CDEV_BPF	8	/* /dev/bpf: packet filter, cloning (net/bpf.c) */
#define CDEV_PF		9	/* /dev/pf: pf(4) control, cloning (KOPTIONS pf) */
#define CDEV_MPSS	11	/* /dev/mpss: the modem processor (qcmpss.c) */
/* wave1-ipc: pseudo-terminals (OpenBSD names, our own majors) */
#define CDEV_AUDIO	12	/* /dev/audio0, audioctl0, audiosink: cloning (audio.c) */
#define CDEV_PTS	13	/* /dev/ttyXX: pty slaves */
#define CDEV_PTC	14	/* /dev/ptyXX: pty masters */
#define CDEV_PTM	15	/* /dev/ptm: PTMGET */
#define CDEV_VCONS	10	/* /dev/ttyV<n>: virtio console port 0 */
#define CDEV_FD		16	/* /dev/fd/<n>, stdin, stdout, stderr: fd(4) */
#define CDEV_KLOG	17	/* /dev/klog: syslogd(8), subr_log.c */
void	log_init(void);

extern const struct cdevsw *cdevsw[NCDEV];
void	cdev_register(int major, const struct cdevsw *);
void	devfs_populate(void);
#endif
