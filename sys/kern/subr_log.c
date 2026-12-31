/*
 * /dev/klog and sendsyslog(2), after OpenBSD's subr_log.c: syslogd reads the
 * kernel's messages from klog and hands it one end of a socket pair, which is
 * where every syslog(3) message goes.  With no syslogd they are printed, so
 * they stay in the kernel's log, and syslogd gets them from there later.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/conf.h>
#include <sys/vnode.h>
#include <sys/uio.h>
#include <sys/file.h>
#include <sys/filedesc.h>
#include <sys/socket.h>
#include <sys/socketvar.h>
#include <sys/syscallargs.h>
#include <sys/event.h>
#include <sys/fcntl.h>
#include <sys/filio.h>
#include <sys/poll.h>
#include <sys/rwlock.h>
#include <sys/mutex.h>
#include <sys/timeout.h>
#include <sys/msgbuf.h>

#define LOG_MAXLINE	8192
#define LOG_TICK	200		/* ms between looks for new text */
#define LIOCSFD		_IOW('l', 127, int)

static struct file	*syslogf;	/* syslogd's socket; syslogf_lock */
static struct rwlock	 syslogf_lock = RWLOCK_INITIALIZER("syslogf");

static int		 log_open;
static struct mutex	 log_kq_mtx = MUTEX_INITIALIZER(IPL_HIGH);
static struct klist	 log_klist;
static void		 logtick(void *);
static struct timeout	 log_tmo = TIMEOUT_INITIALIZER(logtick, NULL);

static int
logopen(dev_t dev, int flags, struct proc *p)
{
	if (atomic_swap_uint(&log_open, 1) != 0)
		return EBUSY;
	timeout_add_msec(&log_tmo, LOG_TICK);
	return 0;
}

static int
logclose(dev_t dev, int flags, struct proc *p)
{
	struct file *fp;

	rw_enter_write(&syslogf_lock);
	fp = syslogf;
	syslogf = NULL;
	rw_exit_write(&syslogf_lock);
	if (fp != NULL)
		FRELE(fp, p);
	timeout_del_barrier(&log_tmo);
	atomic_swap_uint(&log_open, 0);
	return 0;
}

static int
logread(dev_t dev, struct uio *uio, int ioflag)
{
	char buf[256];
	size_t n;
	int err;

	while (klog_avail() == 0) {
		if (ioflag & IO_NDELAY)
			return EWOULDBLOCK;
		if ((err = tsleep_nsec(&log_klist, PZERO | PCATCH, "klog",
		    MSEC_TO_NSEC(LOG_TICK))) != 0 && err != EWOULDBLOCK)
			return err;
	}
	while (uio->uio_resid > 0 &&
	    (n = klog_read(buf, MIN(sizeof(buf), uio->uio_resid))) > 0)
		if ((err = uiomove(buf, n, uio)) != 0)
			return err;
	return 0;
}

static int
logioctl(dev_t dev, u_long cmd, void *data, int fflag, struct proc *p)
{
	struct file *fp, *old;
	int err;

	switch (cmd) {
	case FIONREAD:
		*(int *)data = klog_avail();
		return 0;
	case FIONBIO:
	case FIOASYNC:
		return 0;
	case LIOCSFD:
		if ((err = suser(p)) != 0 ||
		    (err = getsock(p, *(int *)data, &fp)) != 0)
			return err;
		rw_enter_write(&syslogf_lock);
		old = syslogf;
		syslogf = fp;
		rw_exit_write(&syslogf_lock);
		if (old != NULL)
			FRELE(old, p);
		return 0;
	}
	return ENOTTY;
}

static int
logpoll(dev_t dev, int events, struct proc *p)
{
	return klog_avail() ? events & (POLLIN | POLLRDNORM) : 0;
}

/* kprintf runs in places that must not wake anybody: look now and then */
static void
logtick(void *arg)
{
	if (klog_avail()) {
		knote(&log_klist, 0);
		wakeup(&log_klist);
	}
	timeout_add_msec(&log_tmo, LOG_TICK);
}

static void
filt_logdetach(struct knote *kn)
{
	klist_remove(&log_klist, kn);
}

static int
filt_logread(struct knote *kn, long hint)
{
	kn->kn_data = klog_avail();
	return kn->kn_data != 0;
}

static int
filt_logmodify(struct kevent *kev, struct knote *kn)
{
	int active;

	mtx_enter(&log_kq_mtx);
	active = knote_modify(kev, kn);
	mtx_leave(&log_kq_mtx);
	return active;
}

static int
filt_logprocess(struct knote *kn, struct kevent *kev)
{
	int active;

	mtx_enter(&log_kq_mtx);
	active = knote_process(kn, kev);
	mtx_leave(&log_kq_mtx);
	return active;
}

static const struct filterops log_filtops = {
	.f_flags = FILTEROP_ISFD | FILTEROP_MPSAFE, .f_detach = filt_logdetach,
	.f_event = filt_logread, .f_modify = filt_logmodify,
	.f_process = filt_logprocess,
};

static int
logkqfilter(dev_t dev, struct knote *kn)
{
	if (kn->kn_filter != EVFILT_READ)
		return EINVAL;
	kn->kn_fop = &log_filtops;
	klist_insert(&log_klist, kn);
	return 0;
}

static const struct cdevsw log_cdevsw = {
	.d_name = "klog", .d_open = logopen, .d_close = logclose,
	.d_read = logread, .d_ioctl = logioctl, .d_poll = logpoll,
	.d_kqfilter = logkqfilter,
};

void
log_init(void)
{
	klist_init_mutex(&log_klist, &log_kq_mtx);
	cdev_register(CDEV_KLOG, &log_cdevsw);
}

/* into syslogd's socket; ENOTCONN when there is none */
static int
log_send(struct proc *p, const char *ubuf, size_t len)
{
	struct file *fp;
	struct iovec iov = { .iov_base = (void *)ubuf, .iov_len = len };
	struct uio uio = { .uio_iov = &iov, .uio_iovcnt = 1,
	    .uio_resid = len, .uio_segflg = UIO_USERSPACE,
	    .uio_rw = UIO_WRITE, .uio_procp = p };
	int err;

	rw_enter_read(&syslogf_lock);
	if ((fp = syslogf) != NULL)
		FREF(fp);
	rw_exit_read(&syslogf_lock);
	if (fp == NULL)
		return ENOTCONN;
	err = sosend(fp->f_data, NULL, &uio, NULL, NULL,
	    (fp->f_flag & FNONBLOCK) ? MSG_DONTWAIT : 0);
	FRELE(fp, p);
	return err;
}

int
sys_sendsyslog(struct proc *p, void *v, register_t *retval)
{
	struct sys_sendsyslog_args /* {
		syscallarg(const char *) buf;
		syscallarg(size_t) nbyte;
		syscallarg(int) flags;
	} */ *uap = v;
	size_t n = MIN(SCARG(uap, nbyte), LOG_MAXLINE);
	char buf[256];
	int err;

	if ((err = log_send(p, SCARG(uap, buf), n)) == 0)
		return 0;
	n = MIN(n, sizeof(buf) - 1);
	if ((err = copyin(SCARG(uap, buf), buf, n)) != 0)
		return err;
	buf[n] = 0;
	printf("syslog: %s%s", buf, (n && buf[n - 1] == '\n') ? "" : "\n");
	return 0;
}
