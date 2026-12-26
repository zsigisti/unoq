/* Character devices: vnodes that dispatch to a cdevsw. */
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/vnode.h>
#include <sys/conf.h>
#include <sys/uio.h>
#include <sys/tty.h>
#include <sys/poll.h>
#include <sys/fcntl.h>
#include <sys/stat.h>
#include <sys/malloc.h>
#include <sys/file.h>
#include <sys/event.h>
#include <sys/timeout.h>
#include <sys/rwlock.h>
#include <sys/kprof.h>
#include <sys/crash.h>
#include <machine/cpu.h>

const struct cdevsw *cdevsw[NCDEV];

void
cdev_register(int maj, const struct cdevsw *sw)
{
	if (maj >= 0 && maj < NCDEV)
		cdevsw[maj] = sw;
}

static const struct cdevsw *
sw_of(struct vnode *vp)
{
	unsigned m = major(vp->v_rdev);
	if (vp->v_type != VCHR)
		return NULL;
	return m < NCDEV ? cdevsw[m] : NULL;
}

/* fcntl(2) F_SETOWN on a terminal goes to the tty's sigio registration */
struct tty *
spec_tty(struct vnode *vp)
{
	const struct cdevsw *sw = sw_of(vp);

	return sw != NULL && sw->d_tty != NULL ? sw->d_tty(vp->v_rdev) :
	    NULL;
}

/*
 * Block devices: open/close/ioctl through the bdevsw; reads and writes
 * go through the matching raw device (no buffering for user I/O).
 */
static const struct cdevsw *
bsw_raw(struct vnode *vp)
{
	if (vp->v_type == VBLK && major(vp->v_rdev) == BDEV_DISK)
		return cdevsw[CDEV_RDISK];
	return NULL;
}

static int
spec_open(struct vnode *vp, int mode, struct proc *p)
{
	const struct cdevsw *sw = sw_of(vp);

	if (vp->v_type == VBLK) {
		const struct bdevsw *bs = bdevsw_lookup(vp->v_rdev);
		if (bs == NULL)
			return ENXIO;
		return bs->d_open ? bs->d_open(vp->v_rdev, mode, p) : 0;
	}
	if (vp->v_type != VCHR || sw == NULL)
		return ENXIO;
	return sw->d_open ? sw->d_open(vp->v_rdev, mode, p) : 0;
}

static int
spec_close(struct vnode *vp, int fflag, struct proc *p)
{
	const struct cdevsw *sw = sw_of(vp);
	if (vp->v_type == VBLK) {
		const struct bdevsw *bs = bdevsw_lookup(vp->v_rdev);
		return bs && bs->d_close ? bs->d_close(vp->v_rdev, fflag, p) : 0;
	}
	return sw && sw->d_close ? sw->d_close(vp->v_rdev, fflag, p) : 0;
}

static int
spec_read(struct vnode *vp, struct uio *uio, int ioflag)
{
	const struct cdevsw *sw = sw_of(vp) ? sw_of(vp) : bsw_raw(vp);
	return sw && sw->d_read ? sw->d_read(vp->v_rdev, uio, ioflag) : ENXIO;
}

static int
spec_write(struct vnode *vp, struct uio *uio, int ioflag)
{
	const struct cdevsw *sw = sw_of(vp) ? sw_of(vp) : bsw_raw(vp);
	return sw && sw->d_write ? sw->d_write(vp->v_rdev, uio, ioflag) : ENXIO;
}

static int
spec_ioctl(struct vnode *vp, u_long cmd, void *data, int fflag, struct proc *p)
{
	const struct cdevsw *sw = sw_of(vp);
	if (vp->v_type == VBLK) {
		const struct bdevsw *bs = bdevsw_lookup(vp->v_rdev);
		return bs && bs->d_ioctl ?
		    bs->d_ioctl(vp->v_rdev, cmd, data, fflag, p) : ENOTTY;
	}
	return sw && sw->d_ioctl ? sw->d_ioctl(vp->v_rdev, cmd, data, fflag, p) :
	    ENOTTY;
}

static int
spec_poll(struct vnode *vp, int events, struct proc *p)
{
	const struct cdevsw *sw = sw_of(vp);
	if (sw && sw->d_poll)
		return sw->d_poll(vp->v_rdev, events, p);
	return events & (POLLIN | POLLOUT | POLLRDNORM | POLLWRNORM);
}

/*
 * kqueue on a character device.  A driver with d_kqfilter does it
 * itself (bpf).  For the rest, the knote is re-evaluated from d_poll:
 * its klist is checked every clock tick by a timeout while any such
 * knote exists, so readiness shows up within 10 ms without each driver
 * (ttys, ptys, the console, gpio, rtc …) needing its own filter.  A
 * device without d_poll is always ready, like OpenBSD's seltrue.
 */
/*
 * spec_poll_lock is the klist's lock and also covers the knotes' kn_data
 * and kn_flags; it sleeps because d_poll takes a tty's t_lock.  Order:
 * spec_poll_lock, then t_lock.
 */
static struct rwlock	spec_poll_lock = RWLOCK_INITIALIZER("specpoll");
static struct klist	spec_pollklist;		/* cdev_init(): spec_poll_lock */
static void		spec_polltick(void *);
static struct timeout	spec_polltmo = TIMEOUT_INITIALIZER(spec_polltick, NULL);

static void
spec_polltick(void *arg)
{
	/* unlocked peek: an insert re-arms us if we miss it (not pending) */
	if (klist_empty(&spec_pollklist))
		return;
	knote(&spec_pollklist, 0);
	timeout_add_msec(&spec_polltmo, 10);
}

static void
filt_specdetach(struct knote *kn)
{
	klist_remove(&spec_pollklist, kn);
}

static int
filt_specevent(struct knote *kn, long hint)
{
	struct vnode *vp = kn->kn_fp->f_data;
	int want = kn->kn_filter == EVFILT_READ ? POLLIN | POLLRDNORM :
	    POLLOUT | POLLWRNORM;
	int rev = spec_poll(vp, want, curproc);

	if (rev & (POLLHUP | POLLERR | POLLNVAL))
		kn->kn_flags |= EV_EOF;
	kn->kn_data = (rev & want) ? 1 : 0;
	return (rev & (want | POLLHUP | POLLERR | POLLNVAL)) != 0;
}

static int
filt_specmodify(struct kevent *kev, struct knote *kn)
{
	int active;

	rw_enter_write(&spec_poll_lock);
	active = knote_modify(kev, kn);
	rw_exit_write(&spec_poll_lock);
	return active;
}

static int
filt_specprocess(struct knote *kn, struct kevent *kev)
{
	int active;

	rw_enter_write(&spec_poll_lock);
	active = knote_process(kn, kev);
	rw_exit_write(&spec_poll_lock);
	return active;
}

static const struct filterops spec_pollfiltops = {
	.f_flags = FILTEROP_ISFD | FILTEROP_MPSAFE, .f_detach = filt_specdetach,
	.f_event = filt_specevent,
	.f_modify = filt_specmodify, .f_process = filt_specprocess,
};

static int
filt_spectrue(struct knote *kn, long hint)
{
	kn->kn_data = 0;
	return 1;
}

static void
filt_nodetach(struct knote *kn)
{
}

static int
filt_truemodify(struct kevent *kev, struct knote *kn)
{
	return knote_modify(kev, kn);	/* no state but the knote's own */
}

static int
filt_trueprocess(struct knote *kn, struct kevent *kev)
{
	return knote_process(kn, kev);
}

static const struct filterops spec_truefiltops = {
	.f_flags = FILTEROP_ISFD | FILTEROP_MPSAFE, .f_detach = filt_nodetach,
	.f_event = filt_spectrue,
	.f_modify = filt_truemodify, .f_process = filt_trueprocess,
};

int
spec_kqfilter(struct vnode *vp, struct knote *kn)
{
	const struct cdevsw *sw = sw_of(vp);

	if (kn->kn_filter != EVFILT_READ && kn->kn_filter != EVFILT_WRITE &&
	    kn->kn_filter != EVFILT_EXCEPT)
		return EINVAL;
	if (sw && sw->d_kqfilter)
		return sw->d_kqfilter(vp->v_rdev, kn);
	if (kn->kn_filter == EVFILT_EXCEPT)
		return EINVAL;
	if (sw == NULL || sw->d_poll == NULL) {
		kn->kn_fop = &spec_truefiltops;
		return 0;
	}
	kn->kn_fop = &spec_pollfiltops;
	klist_insert(&spec_pollklist, kn);
	if (!timeout_pending(&spec_polltmo))
		timeout_add_msec(&spec_polltmo, 10);
	return 0;
}

static int
spec_fsync(struct vnode *vp)
{
	return 0;
}

int	tmpfs_spec_getattr(struct vnode *, struct vattr *);
int	tmpfs_spec_setattr(struct vnode *, struct vattr *);
void	tmpfs_spec_inactive(struct vnode *);

const struct vops spec_vops = {
	.vop_open = spec_open,
	.vop_close = spec_close,
	.vop_read = spec_read,
	.vop_write = spec_write,
	.vop_ioctl = spec_ioctl,
	.vop_poll = spec_poll,
	.vop_fsync = spec_fsync,
	.vop_getattr = tmpfs_spec_getattr,
	.vop_setattr = tmpfs_spec_setattr,
	.vop_inactive = tmpfs_spec_inactive,
};

/*
 * ---------------- cloning devices ----------------
 * As OpenBSD's spec_open_clone(): an open of a D_CLONE node allocates a
 * unit and opens minor (unit << CLONE_SHIFT) on a private vnode that
 * points back at the node (attributes come from there).  The unit is
 * released when the last reference to the private vnode goes away.
 */
static uint8_t clone_units[NCDEV][CLONE_MAX / 8];	/* under clone_mtx */
static struct mutex clone_mtx = MUTEX_INITIALIZER_FLAGS(IPL_HIGH, "clone", 0);
static uint8_t cdev_cloning[NCDEV];

void
cdev_setclone(int maj)
{
	if (maj >= 0 && maj < NCDEV)
		cdev_cloning[maj] = 1;
}

int
spec_isclone(struct vnode *vp)
{
	const struct cdevsw *sw = sw_of(vp);
	return sw != NULL && cdev_cloning[major(vp->v_rdev)] &&
	    (minor(vp->v_rdev) >> CLONE_SHIFT) == 0;
}

static int
clone_getattr(struct vnode *vp, struct vattr *va)
{
	struct vnode *pvp = vp->v_data;
	int err = VOP(pvp, getattr)(pvp, va);

	if (err == 0)
		va->va_rdev = vp->v_rdev;
	return err;
}

static int
clone_setattr(struct vnode *vp, struct vattr *va)
{
	struct vnode *pvp = vp->v_data;
	return VOP(pvp, setattr)(pvp, va);
}

static void
clone_inactive(struct vnode *vp)
{
	unsigned maj = major(vp->v_rdev);
	unsigned unit = minor(vp->v_rdev) >> CLONE_SHIFT;

	mtx_enter(&clone_mtx);
	clone_units[maj][unit / 8] &= ~(1 << (unit % 8));
	mtx_leave(&clone_mtx);
	vrele(vp->v_data);
	free(vp, M_DEVBUF, sizeof(*vp));
}

static const struct vops clone_vops = {
	.vop_open = spec_open,
	.vop_close = spec_close,
	.vop_read = spec_read,
	.vop_write = spec_write,
	.vop_ioctl = spec_ioctl,
	.vop_poll = spec_poll,
	.vop_fsync = spec_fsync,
	.vop_getattr = clone_getattr,
	.vop_setattr = clone_setattr,
	.vop_inactive = clone_inactive,
};

int
spec_open_clone(struct vnode *vp, int mode, struct proc *p,
    struct vnode **vpp)
{
	unsigned maj = major(vp->v_rdev), unit;
	struct vnode *cvp;
	int err;

	mtx_enter(&clone_mtx);
	for (unit = 1; unit < CLONE_MAX; unit++)
		if (!(clone_units[maj][unit / 8] & (1 << (unit % 8))))
			break;
	if (unit == CLONE_MAX) {
		mtx_leave(&clone_mtx);
		return EBUSY;
	}
	clone_units[maj][unit / 8] |= 1 << (unit % 8);
	mtx_leave(&clone_mtx);
	vref(vp);
	cvp = vnalloc(VCHR, &clone_vops, vp, vp->v_mount);
	cvp->v_rdev = makedev(maj, minor(vp->v_rdev) | unit << CLONE_SHIFT);
	if ((err = spec_open(cvp, mode, p)) != 0) {
		vrele(cvp);
		return err;
	}
	*vpp = cvp;
	return 0;
}

/* ---------------- console tty ---------------- */

static struct tty constty_s;
struct tty *constty = &constty_s;

static void
cons_oproc(struct tty *tp, int c)
{
	(void)tp;
	cnputc_tty(c);
}

void (*uart_rxwake)(void);

int
uart_rxchar(int c)
{
	return tty_rint(constty, c);
}

static int
cons_open(dev_t dev, int flags, struct proc *p)
{
	return ttyopen(constty, p, flags);
}

static int
cons_close(dev_t dev, int flags, struct proc *p)
{
	return ttyclose(constty, p);
}

static int
cons_read(dev_t dev, struct uio *uio, int ioflag)
{
	return ttread(constty, uio, ioflag);
}

static int
cons_write(dev_t dev, struct uio *uio, int ioflag)
{
	return ttwrite(constty, uio, ioflag);
}

static int
cons_ioctl(dev_t dev, u_long cmd, void *data, int fflag, struct proc *p)
{
	return ttioctl(constty, cmd, data, fflag, p);
}

static int
cons_poll(dev_t dev, int events, struct proc *p)
{
	return ttpoll(constty, events, p);
}

static struct tty *
cons_tty(dev_t dev)
{
	return constty;
}

static const struct cdevsw cons_sw = {
	"cons", cons_open, cons_close, cons_read, cons_write, cons_ioctl,
	cons_poll, cons_tty, NULL
};

/* ---------------- /dev/tty: the controlling terminal ---------------- */

static struct tty *
ctty(struct proc *p)
{
	struct session *s;
	struct tty *tp = NULL;

	if (!(p->p_p->ps_flags & PS_CONTROLT))
		return NULL;
	/*
	 * The tty itself outlives this (ttys are not freed while a vnode
	 * names them); only the session links need the lock.
	 */
	PROCTREE_LOCK();
	if (p->p_p->ps_pgrp != NULL) {
		s = p->p_p->ps_pgrp->pg_session;
		tp = s->s_ttyp;
		/* a pty may have been handed to another session since */
		if (tp && tp != constty && tp->t_session != s)
			tp = NULL;
	}
	PROCTREE_UNLOCK();
	return tp;
}

static int
ctty_open(dev_t dev, int flags, struct proc *p)
{
	return ctty(p) ? 0 : ENXIO;
}

static int
ctty_read(dev_t dev, struct uio *uio, int ioflag)
{
	struct tty *tp = ctty(curproc);
	return tp ? ttread(tp, uio, ioflag) : EIO;
}

static int
ctty_write(dev_t dev, struct uio *uio, int ioflag)
{
	struct tty *tp = ctty(curproc);
	return tp ? ttwrite(tp, uio, ioflag) : EIO;
}

static int
ctty_ioctl(dev_t dev, u_long cmd, void *data, int fflag, struct proc *p)
{
	struct tty *tp = ctty(p);
	if (tp == NULL)
		return EIO;
	if (cmd == TIOCSCTTY)
		return EINVAL;
	return ttioctl(tp, cmd, data, fflag, p);
}

static int
ctty_poll(dev_t dev, int events, struct proc *p)
{
	struct tty *tp = ctty(p);
	return tp ? ttpoll(tp, events, p) : POLLERR;
}

static const struct cdevsw ctty_sw = {
	"ctty", ctty_open, NULL, ctty_read, ctty_write, ctty_ioctl, ctty_poll,
	NULL, NULL
};

/* ---------------- /dev/null, /dev/zero, /dev/crash, /dev/kprof ---------------- */

static int
mem_read(dev_t dev, struct uio *uio, int ioflag)
{
	static const char zeros[512];

	int err = 0;

	switch (minor(dev)) {
	case 2:
		return 0;
	case 3:
		return 0;
	case 4:
		return kprof_read(uio);
	}
	while (uio->uio_resid > 0 && err == 0)
		err = uiomove((void *)zeros, MIN(sizeof(zeros),
		    uio->uio_resid), uio);
	return err;
}

static int
mem_write(dev_t dev, struct uio *uio, int ioflag)
{
	if (minor(dev) == 3)
		return crash_write(uio);
	if (minor(dev) == 4)
		return kprof_write(uio);
	uio->uio_offset += uio->uio_resid;
	uio->uio_resid = 0;
	return 0;
}

static const struct cdevsw mem_sw = {
	"mem", NULL, NULL, mem_read, mem_write, NULL, NULL, NULL, NULL
};

/* ---------------- /dev/random ---------------- */

void	arc4random_buf(void *, size_t);

static int
rnd_read(dev_t dev, struct uio *uio, int ioflag)
{
	char buf[256];
	int err = 0;

	/* the generator has its own lock (rnd_lock) */
	while (uio->uio_resid > 0 && err == 0) {
		size_t n = MIN(sizeof(buf), uio->uio_resid);
		arc4random_buf(buf, n);
		err = uiomove(buf, n, uio);
	}
	memset(buf, 0, sizeof(buf));
	__asm volatile("" ::: "memory");
	return err;
}

void	rnd_add_entropy(const void *, size_t);

static int
rnd_write(dev_t dev, struct uio *uio, int ioflag)
{
	char buf[256];

	while (uio->uio_resid > 0) {
		size_t n = MIN(sizeof(buf), uio->uio_resid);
		int err = uiomove(buf, n, uio);
		if (err)
			return err;
		rnd_add_entropy(buf, n);
	}
	return 0;
}

static const struct cdevsw rnd_sw = {
	"random", NULL, NULL, rnd_read, rnd_write, NULL, NULL, NULL, NULL
};

/* /dev/fd/<n>: the open succeeds here, open(2) makes a dup of it (do_open) */
static const struct cdevsw fd_sw = {
	"fd", NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL
};

void
cdev_init(void)
{
	klist_init_rwlock(&spec_pollklist, &spec_poll_lock);
	tty_init(constty, "console", cons_oproc);
	constty->t_dev = makedev(CDEV_CONS, 0);
	cdev_register(CDEV_CONS, &cons_sw);
	cdev_register(CDEV_CTTY, &ctty_sw);
	cdev_register(CDEV_MEM, &mem_sw);
	cdev_register(CDEV_RANDOM, &rnd_sw);
	cdev_register(CDEV_FD, &fd_sw);
}
