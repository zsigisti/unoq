/*
 * Pseudo-terminals, after OpenBSD's tty_pty.c: master /dev/ptyXX and
 * slave /dev/ttyXX pairs plus /dev/ptm, whose PTMGET ioctl hands a
 * fresh pair to openpty(3).  The slave runs the normal line discipline
 * (tty.c); its output goes to t_outq, which the master reads, and what
 * the master writes is fed to the discipline as typed input.
 *
 * Differences from OpenBSD: pairs and their /dev nodes are created on
 * demand (the /dev tmpfs is built at boot), a pair is only reused once
 * both sides are fully closed (so no revoke is needed to take it over),
 * and closing the master hangs the slave up for good: slave reads EOF,
 * writes fail with EIO until it is closed.
 */
#include <sys/systm.h>
#include <sys/rwlock.h>
#include <sys/malloc.h>
#include <sys/proc.h>
#include <sys/tty.h>
#include <sys/conf.h>
#include <sys/uio.h>
#include <sys/file.h>
#include <sys/filedesc.h>
#include <sys/fcntl.h>
#include <sys/filio.h>
#include <sys/poll.h>
#include <sys/signal.h>
#include <sys/vnode.h>
#include <machine/cpu.h>

#define NPTY_MAX	256
#define TTY_LETTERS	"pqrstuvwxyzPQRST"
#define TTY_SUFFIX	"0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ"

struct pt_softc {
	struct tty	pt_tty;
	int		pt_flags;
	u_char		pt_send;	/* TIOCPKT_* status for the master */
	u_char		pt_ucntl;
	int		pt_masteropen;
	int		pt_reserved;	/* PTMGET picked it, master not open yet */
	int		pt_rchan;	/* master readers sleep here */
	char		pt_pn[16];	/* /dev/ptyXX */
	char		pt_sn[16];	/* /dev/ttyXX */
};
#define PF_PKT		0x08		/* packet mode */
#define PF_STOPPED	0x10		/* user told stopped */
#define PF_REMOTE	0x20		/* remote and flow controlled input */
#define PF_NOSTOP	0x40
#define PF_UCNTL	0x80		/* user control mode */
#define PF_SLAVEGONE	0x100		/* slave was open and is closed: EOF */

static struct pt_softc *pt_softc[NPTY_MAX];
static int npty;
static struct termios pty_deftermios;

void	make_node(const char *, enum vtype, mode_t, dev_t);
int	vn_open(struct proc *, int, const char *, int, mode_t,
	    struct vnode **);

static struct pt_softc *
pty_sc(dev_t dev)
{
	int m = minor(dev);

	return m >= 0 && m < __atomic_load_n(&npty, __ATOMIC_ACQUIRE) ?
	    pt_softc[m] : NULL;
}

static void
ptcwakeup(struct pt_softc *pti, int flag)
{
	if (flag & FREAD)
		ttywakeup(&pti->pt_tty, &pti->pt_rchan);
	if (flag & FWRITE)
		ttywakeup(&pti->pt_tty, &pti->pt_tty.t_rawq);
}

/* t_oproc: one byte of slave output (echo included) */
static void
pty_oproc(struct tty *tp, int c)
{
	ttyq_put(&tp->t_outq, c);	/* full: dropped (echo only) */
}

/* t_start: output was queued */
static void
pty_start(struct tty *tp)
{
	struct pt_softc *pti = tp->t_sc;

	if (tp->t_state & TS_STOPPED)
		return;
	if (pti->pt_flags & PF_STOPPED) {
		pti->pt_flags &= ~PF_STOPPED;
		pti->pt_send = TIOCPKT_START;
	}
	ptcwakeup(pti, FREAD);
}

/* t_notify: flush, stop and start events for packet mode */
static void
pty_notify(struct tty *tp, int pkt)
{
	struct pt_softc *pti = tp->t_sc;

	if (pkt & TIOCPKT_STOP) {
		pti->pt_flags |= PF_STOPPED;
		pti->pt_send = (pti->pt_send & ~TIOCPKT_START) | TIOCPKT_STOP;
	}
	if (pkt & TIOCPKT_START) {
		pti->pt_flags &= ~PF_STOPPED;
		pti->pt_send = (pti->pt_send & ~TIOCPKT_STOP) | TIOCPKT_START;
	}
	pti->pt_send |= pkt & (TIOCPKT_FLUSHREAD | TIOCPKT_FLUSHWRITE);
	ptcwakeup(pti, FREAD | FWRITE);
}

static void
ptydevname(int minor, struct pt_softc *pti)
{
	char l = TTY_LETTERS[minor / (sizeof(TTY_SUFFIX) - 1)];
	char s = TTY_SUFFIX[minor % (sizeof(TTY_SUFFIX) - 1)];

	snprintf(pti->pt_pn, sizeof(pti->pt_pn), "/dev/pty%c%c", l, s);
	snprintf(pti->pt_sn, sizeof(pti->pt_sn), "/dev/tty%c%c", l, s);
}

/*
 * A free pair: both sides closed and not handed out by another PTMGET
 * that has yet to open the master (pt_reserved, cleared there).  Grows
 * the table (and /dev) on demand.  pty_tablelock serialises this;
 * pt_softc[] entries are published before npty (pty_sc reads unlocked).
 */
static struct rwlock pty_tablelock = RWLOCK_INITIALIZER("ptytable");

static int
pty_getfree(void)
{
	struct pt_softc *pti;
	int i;

	rw_enter_write(&pty_tablelock);
	for (i = 0; i < npty; i++) {
		pti = pt_softc[i];
		srw_enter(&pti->pt_tty.t_lock);
		if (!pti->pt_masteropen && pti->pt_tty.t_openers == 0 &&
		    !pti->pt_reserved) {
			pti->pt_reserved = 1;
			srw_exit(&pti->pt_tty.t_lock);
			rw_exit_write(&pty_tablelock);
			return i;
		}
		srw_exit(&pti->pt_tty.t_lock);
	}
	if (npty >= NPTY_MAX) {
		rw_exit_write(&pty_tablelock);
		return -1;
	}
	pti = malloc(sizeof(*pti), M_DEVBUF, M_WAITOK | M_ZERO);
	i = npty;
	tty_setup(&pti->pt_tty, NULL, pty_oproc);
	pti->pt_tty.t_dev = makedev(CDEV_PTS, i);
	pti->pt_tty.t_start = pty_start;
	pti->pt_tty.t_notify = pty_notify;
	pti->pt_tty.t_sc = pti;
	ptydevname(i, pti);
	pti->pt_tty.t_name = pti->pt_sn + 5;
	pti->pt_reserved = 1;
	pt_softc[i] = pti;
	__atomic_store_n(&npty, npty + 1, __ATOMIC_RELEASE);
	make_node(pti->pt_pn, VCHR, 0666, makedev(CDEV_PTC, i));
	make_node(pti->pt_sn, VCHR, 0666, makedev(CDEV_PTS, i));
	rw_exit_write(&pty_tablelock);
	return i;
}

/* ---------------- slave ---------------- */

static int
ptsopen_l(dev_t dev, int flag, struct proc *p)
{
	struct pt_softc *pti = pty_sc(dev);
	struct tty *tp;

	if (pti == NULL)
		return ENXIO;
	tp = &pti->pt_tty;
	if (!pti->pt_masteropen)
		return EIO;
	if (!(tp->t_state & TS_ISOPEN)) {
		tp->t_termios = pty_deftermios;
		tp->t_state &= ~(TS_EOF | TS_STOPPED);
	}
	ttyopen(tp, p, flag);
	pti->pt_flags &= ~PF_SLAVEGONE;
	ptcwakeup(pti, FREAD | FWRITE);
	return 0;
}

static int
ptsclose_l(dev_t dev, int flag, struct proc *p)
{
	struct pt_softc *pti = pty_sc(dev);
	struct tty *tp = &pti->pt_tty;

	ttyclose(tp, p);
	if (tp->t_openers == 0) {
		/* last close: the terminal leaves its session */
		PROCTREE_LOCK();
		tp->t_session = NULL;
		tp->t_pgrp = NULL;
		PROCTREE_UNLOCK();
		ttyflush(tp, FREAD);
		/* like OpenBSD's ttyclose() dropping carrier */
		pti->pt_flags |= PF_SLAVEGONE;
	}
	ptcwakeup(pti, FREAD | FWRITE);
	return 0;
}

static int
ptsread_l(dev_t dev, struct uio *uio, int flag)
{
	struct pt_softc *pti = pty_sc(dev);
	int err;

	err = ttread(&pti->pt_tty, uio, flag);
	ptcwakeup(pti, FWRITE);
	return err;
}

static int
ptswrite_l(dev_t dev, struct uio *uio, int flag)
{
	struct pt_softc *pti = pty_sc(dev);

	return ttwrite(&pti->pt_tty, uio, flag);
}

static int
ptspoll_l(dev_t dev, int events, struct proc *p)
{
	return ttpoll(&pty_sc(dev)->pt_tty, events, p);
}

static struct tty *
ptytty(dev_t dev)
{
	struct pt_softc *pti = pty_sc(dev);

	return pti ? &pti->pt_tty : NULL;
}

/* ---------------- master ---------------- */

static int
ptcopen_l(dev_t dev, int flag, struct proc *p)
{
	struct pt_softc *pti = pty_sc(dev);
	struct tty *tp;

	if (pti == NULL)
		return ENXIO;
	tp = &pti->pt_tty;
	if (pti->pt_masteropen)
		return EIO;
	pti->pt_masteropen = 1;
	pti->pt_reserved = 0;
	tp->t_state &= ~(TS_ZOMBIE | TS_STOPPED);
	ttyq_flush(&tp->t_outq);
	tp->t_lflag &= ~EXTPROC;
	/* a reused pair starts at a new pair's size, not the last session's */
	tp->t_winsize.ws_row = 24;
	tp->t_winsize.ws_col = 80;
	tp->t_winsize.ws_xpixel = tp->t_winsize.ws_ypixel = 0;
	pti->pt_flags = 0;
	pti->pt_send = 0;
	pti->pt_ucntl = 0;
	return 0;
}

static int
ptcclose_l(dev_t dev, int flag, struct proc *p)
{
	struct pt_softc *pti = pty_sc(dev);
	struct tty *tp = &pti->pt_tty;

	pti->pt_masteropen = 0;
	pti->pt_flags = 0;
	if (tp->t_state & TS_ISOPEN)
		ttyhangup(tp);
	else
		tp->t_state |= TS_ZOMBIE;
	return 0;
}

static int
pty_readc(int c, struct uio *uio)
{
	char ch = (char)c;

	return uiomove(&ch, 1, uio);
}

static int
ptcread_l(dev_t dev, struct uio *uio, int flag)
{
	struct pt_softc *pti = pty_sc(dev);
	struct tty *tp = &pti->pt_tty;
	char buf[256];
	int err, c, n;

	for (;;) {
		if (tp->t_state & TS_ISOPEN) {
			if ((pti->pt_flags & PF_PKT) && pti->pt_send) {
				if ((err = pty_readc(pti->pt_send, uio)) != 0)
					return err;
				if (pti->pt_send & TIOCPKT_IOCTL) {
					n = MIN(uio->uio_resid,
					    sizeof(tp->t_termios));
					err = uiomove(&tp->t_termios, n, uio);
					if (err)
						return err;
				}
				pti->pt_send = 0;
				return 0;
			}
			if ((pti->pt_flags & PF_UCNTL) && pti->pt_ucntl) {
				if ((err = pty_readc(pti->pt_ucntl, uio)) != 0)
					return err;
				pti->pt_ucntl = 0;
				return 0;
			}
		}
		/* queued output stays readable after the slave closed */
		if (ttyq_len(&tp->t_outq) > 0 && !(tp->t_state & TS_STOPPED))
			break;
		if (pti->pt_flags & PF_SLAVEGONE)
			return 0;		/* EOF */
		if (flag & IO_NDELAY)
			return EWOULDBLOCK;
		if ((err = srw_sleep(&pti->pt_rchan, &tp->t_lock, PCATCH,
		    "ptcin", 0)) != 0)
			return err;
	}
	if (pti->pt_flags & (PF_PKT | PF_UCNTL))
		if ((err = pty_readc(0, uio)) != 0)
			return err;
	err = 0;
	while (uio->uio_resid > 0 && err == 0) {
		n = 0;
		while (n < (int)MIN(sizeof(buf), uio->uio_resid) &&
		    (c = ttyq_get(&tp->t_outq)) >= 0)
			buf[n++] = (char)c;
		if (n == 0)
			break;
		err = uiomove(buf, n, uio);
	}
	ttywakeup(tp, &tp->t_outq);		/* slave writers */
	memset(buf, 0, sizeof(buf));	/* no stale input on the stack */
	return err;
}

static int
ptcwrite_l(dev_t dev, struct uio *uio, int flag)
{
	struct pt_softc *pti = pty_sc(dev);
	struct tty *tp = &pti->pt_tty;
	u_char buf[256];
	int cc = 0, i = 0, cnt = 0, err = 0;

again:
	if (!(tp->t_state & TS_ISOPEN))
		goto block;
	if (pti->pt_flags & PF_REMOTE) {
		/* remote mode: input goes to the reader unedited */
		if (ttyq_len(&tp->t_canq) > 0)
			goto block;
		while (uio->uio_resid > 0 &&
		    ttyq_len(&tp->t_canq) < TTYQ_SIZE - 2) {
			cc = MIN(uio->uio_resid, sizeof(buf));
			cc = MIN(cc, TTYQ_SIZE - 2 - ttyq_len(&tp->t_canq));
			if ((err = uiomove(buf, cc, uio)) != 0)
				goto done;
			for (i = 0; i < cc; i++)
				ttyq_put(&tp->t_canq, buf[i]);
			cnt += cc;
		}
		cc = i = 0;
		ttywakeup(tp, &tp->t_canq);
		goto done;
	}
	do {
		if (cc == 0) {
			cc = MIN(uio->uio_resid, sizeof(buf));
			i = 0;
			if ((err = uiomove(buf, cc, uio)) != 0) {
				cc = 0;
				goto done;
			}
			if (!(tp->t_state & TS_ISOPEN)) {
				err = EIO;
				goto done;
			}
		}
		while (i < cc) {
			if (!tty_canroom(tp))
				goto block;
			ttyinput(tp, buf[i++]);
			cnt++;
		}
		cc = i = 0;
	} while (uio->uio_resid > 0);
	goto done;
block:
	/* wait for the slave to open or to read */
	if (tp->t_state & TS_ZOMBIE) {
		err = EIO;
		goto done;
	}
	pty_start(tp);		/* echo of what got in */
	if (flag & IO_NDELAY) {
		if (cnt == 0)
			err = EWOULDBLOCK;
		goto done;
	}
	err = srw_sleep(&tp->t_rawq, &tp->t_lock, PCATCH, "ptcout", 0);
	if (err == 0)
		goto again;
done:
	uio->uio_resid += cc - i;	/* copied in but not taken */
	if (cnt)
		pty_start(tp);
	memset(buf, 0, sizeof(buf));	/* no stale input on the stack */
	return err;
}

static int
ptcpoll_l(dev_t dev, int events, struct proc *p)
{
	struct pt_softc *pti = pty_sc(dev);
	struct tty *tp = &pti->pt_tty;
	int rev = 0;

	selrecord(&tp->t_sel);
	if ((events & (POLLIN | POLLRDNORM)) &&
	    ((ttyq_len(&tp->t_outq) > 0 && !(tp->t_state & TS_STOPPED)) ||
	    ((tp->t_state & TS_ISOPEN) && (((pti->pt_flags & PF_PKT) &&
	    pti->pt_send) || ((pti->pt_flags & PF_UCNTL) && pti->pt_ucntl)))))
		rev |= events & (POLLIN | POLLRDNORM);
	if ((events & (POLLIN | POLLRDNORM)) && (pti->pt_flags & PF_SLAVEGONE))
		rev |= (events & (POLLIN | POLLRDNORM)) | POLLHUP;
	if ((events & (POLLOUT | POLLWRNORM)) && (tp->t_state & TS_ISOPEN) &&
	    ((pti->pt_flags & PF_REMOTE) ? ttyq_len(&tp->t_canq) == 0 :
	    tty_canroom(tp)))
		rev |= events & (POLLOUT | POLLWRNORM);
	if ((events & POLLPRI) && (tp->t_state & TS_ISOPEN) &&
	    (pti->pt_flags & PF_PKT) && pti->pt_send)
		rev |= POLLPRI;
	return rev;
}

/* ---------------- ioctl, both sides ---------------- */


static int
ptyioctl(struct pt_softc *pti, int master, u_long cmd, void *data, int flag,
    struct proc *p)
{
	struct tty *tp = &pti->pt_tty;
	cc_t *cc = tp->t_cc;
	int stop, err;

	if (cmd == TIOCEXT) {
		/* EXTPROC toggled: the master hears about it in packet mode */
		if (*(int *)data) {
			if (pti->pt_flags & PF_PKT) {
				pti->pt_send |= TIOCPKT_IOCTL;
				ptcwakeup(pti, FREAD);
			}
			tp->t_lflag |= EXTPROC;
		} else {
			if ((tp->t_lflag & EXTPROC) &&
			    (pti->pt_flags & PF_PKT)) {
				pti->pt_send |= TIOCPKT_IOCTL;
				ptcwakeup(pti, FREAD);
			}
			tp->t_lflag &= ~EXTPROC;
		}
		return 0;
	}
	if (master) {
		switch (cmd) {
		case TIOCSCTTY:
		case TIOCNOTTY:
		case TIOCSPGRP:
			return ENOTTY;
		case TIOCGPGRP:
			/* the master need not be in the slave's session */
			PROCTREE_LOCK();
			*(int *)data = tp->t_pgrp ? tp->t_pgrp->pg_id : 0;
			PROCTREE_UNLOCK();
			return 0;
		case TIOCPKT:
			if (*(int *)data) {
				if (pti->pt_flags & PF_UCNTL)
					return EINVAL;
				pti->pt_flags |= PF_PKT;
			} else
				pti->pt_flags &= ~PF_PKT;
			return 0;
		case TIOCUCNTL:
			if (*(int *)data) {
				if (pti->pt_flags & PF_PKT)
					return EINVAL;
				pti->pt_flags |= PF_UCNTL;
			} else
				pti->pt_flags &= ~PF_UCNTL;
			return 0;
		case TIOCREMOTE:
			if (*(int *)data)
				pti->pt_flags |= PF_REMOTE;
			else
				pti->pt_flags &= ~PF_REMOTE;
			ttyflush(tp, FREAD | FWRITE);
			return 0;
		case TIOCSETD:
		case TIOCSETA:
		case TIOCSETAW:
		case TIOCSETAF:
			/* a stty from the master must not wait on output */
			ttyq_flush(&tp->t_outq);
			ttywakeup(tp, &tp->t_outq);
			break;
		case TIOCSIG: {
			unsigned int sig = *(unsigned int *)data;
			if (sig >= NSIG || sig == 0)
				return EINVAL;
			if (!(tp->t_lflag & NOFLSH))
				ttyflush(tp, FREAD | FWRITE);
			tty_pgsignal(tp, sig);
			return 0;
		}
		case FIONREAD:
			/* the master reads the output queue */
			*(int *)data = ttyq_len(&tp->t_outq);
			return 0;
		}
	}
	if (cmd == TIOCSETD)
		return *(int *)data == TTYDISC ? 0 : ENXIO;
	err = ttioctl(tp, cmd, data, flag, p);
	if (err == ENOTTY && (pti->pt_flags & PF_UCNTL) &&
	    (cmd == TIOCSBRK || cmd == TIOCCBRK) && !master) {
		/* break conditions go to the master as user commands */
		pti->pt_ucntl = cmd == TIOCSBRK ? TIOCUCNTL_SBRK :
		    TIOCUCNTL_CBRK;
		ptcwakeup(pti, FREAD);
		return 0;
	}
	if ((tp->t_lflag & EXTPROC) && (pti->pt_flags & PF_PKT) &&
	    (cmd == TIOCSETA || cmd == TIOCSETAW || cmd == TIOCSETAF)) {
		pti->pt_send |= TIOCPKT_IOCTL;
		ptcwakeup(pti, FREAD);
	}
	stop = (tp->t_iflag & IXON) && CCEQ(cc[VSTOP], CTRL('s')) &&
	    CCEQ(cc[VSTART], CTRL('q'));
	if (pti->pt_flags & PF_NOSTOP) {
		if (stop) {
			pti->pt_send &= ~TIOCPKT_NOSTOP;
			pti->pt_send |= TIOCPKT_DOSTOP;
			pti->pt_flags &= ~PF_NOSTOP;
			ptcwakeup(pti, FREAD);
		}
	} else {
		if (!stop) {
			pti->pt_send &= ~TIOCPKT_DOSTOP;
			pti->pt_send |= TIOCPKT_NOSTOP;
			pti->pt_flags |= PF_NOSTOP;
			ptcwakeup(pti, FREAD);
		}
	}
	return err;
}

static int
ptsioctl_l(dev_t dev, u_long cmd, void *data, int flag, struct proc *p)
{
	return ptyioctl(pty_sc(dev), 0, cmd, data, flag, p);
}

static int
ptcioctl_l(dev_t dev, u_long cmd, void *data, int flag, struct proc *p)
{
	return ptyioctl(pty_sc(dev), 1, cmd, data, flag, p);
}

/*
 * Both sides of a pair run under the slave tty's t_lock (the master
 * reads its t_outq and feeds its discipline); sleeps let go of it.
 */
#define PTY_LOCKED(name, decl, args)					\
static int								\
name decl								\
{									\
	struct pt_softc *pti = pty_sc(dev);				\
	int r;								\
									\
	if (pti == NULL)						\
		return ENXIO;						\
	srw_enter(&pti->pt_tty.t_lock);					\
	r = name##_l args;						\
	srw_exit(&pti->pt_tty.t_lock);					\
	return r;							\
}
PTY_LOCKED(ptsopen, (dev_t dev, int flag, struct proc *p), (dev, flag, p))
PTY_LOCKED(ptsclose, (dev_t dev, int flag, struct proc *p), (dev, flag, p))
PTY_LOCKED(ptsread, (dev_t dev, struct uio *uio, int flag), (dev, uio, flag))
PTY_LOCKED(ptswrite, (dev_t dev, struct uio *uio, int flag), (dev, uio, flag))
PTY_LOCKED(ptspoll, (dev_t dev, int events, struct proc *p), (dev, events, p))
PTY_LOCKED(ptsioctl, (dev_t dev, u_long cmd, void *data, int flag,
    struct proc *p), (dev, cmd, data, flag, p))
PTY_LOCKED(ptcopen, (dev_t dev, int flag, struct proc *p), (dev, flag, p))
PTY_LOCKED(ptcclose, (dev_t dev, int flag, struct proc *p), (dev, flag, p))
PTY_LOCKED(ptcread, (dev_t dev, struct uio *uio, int flag), (dev, uio, flag))
PTY_LOCKED(ptcwrite, (dev_t dev, struct uio *uio, int flag), (dev, uio, flag))
PTY_LOCKED(ptcpoll, (dev_t dev, int events, struct proc *p), (dev, events, p))
PTY_LOCKED(ptcioctl, (dev_t dev, u_long cmd, void *data, int flag,
    struct proc *p), (dev, cmd, data, flag, p))

static const struct cdevsw pts_sw = {
	"pts", ptsopen, ptsclose, ptsread, ptswrite, ptsioctl, ptspoll, ptytty, NULL
};

static const struct cdevsw ptc_sw = {
	"ptc", ptcopen, ptcclose, ptcread, ptcwrite, ptcioctl, ptcpoll, ptytty, NULL
};

/* ---------------- /dev/ptm ---------------- */

/* open a device node by its /dev path, whatever the caller's root */
static int
ptm_vn_open(struct proc *p, const char *path, struct file **fpp)
{
	struct vnode *rootsave = p->p_p->ps_root, *vp;
	struct file *fp;
	int err;

	p->p_p->ps_root = NULL;
	err = vn_open(p, AT_FDCWD, path, FREAD | FWRITE | O_NOCTTY, 0, &vp);
	p->p_p->ps_root = rootsave;
	if (err)
		return err;
	fp = falloc();
	fp->f_type = DTYPE_VNODE;
	fp->f_ops = &vnops;
	fp->f_data = vp;
	fp->f_flag = FREAD | FWRITE;
	*fpp = fp;
	return 0;
}

/* the slave belongs to the real user, group tty, mode 0620 */
static void
pty_chown(struct proc *p, struct pt_softc *pti)
{
	struct vnode *rootsave = p->p_p->ps_root;
	struct nameidata nd;
	struct vattr va;

	p->p_p->ps_root = NULL;
	ndinit(&nd, LOOKUP, 0, p, AT_FDCWD, pti->pt_sn);
	nd.ni_unveil = UNVEIL_BYPASS;
	if (namei(&nd) == 0) {
		memset(&va, 0xff, sizeof(va));
		va.va_uid = p->p_ucred->cr_ruid;
		va.va_gid = TTY_GID;
		va.va_mode = 0620;
		va.va_atime.tv_nsec = va.va_mtime.tv_nsec = VNOVAL;
		VOP(nd.ni_vp, setattr)(nd.ni_vp, &va);
		nddone(&nd);
	}
	p->p_p->ps_root = rootsave;
}

static int
ptmioctl(dev_t dev, u_long cmd, void *data, int flag, struct proc *p)
{
	struct ptmget *ptm = data;
	struct pt_softc *pti;
	struct file *cfp = NULL, *sfp = NULL;
	int m, err, cfd, sfd;

	if (cmd != PTMGET)
		return EINVAL;
	if ((m = pty_getfree()) < 0)
		return ENXIO;
	pti = pt_softc[m];
	if ((err = ptm_vn_open(p, pti->pt_pn, &cfp)) != 0) {
		srw_enter(&pti->pt_tty.t_lock);
		pti->pt_reserved = 0;
		srw_exit(&pti->pt_tty.t_lock);
		return err;
	}
	pty_chown(p, pti);
	if ((err = ptm_vn_open(p, pti->pt_sn, &sfp)) != 0)
		goto bad;
	if ((err = fd_install(p, cfp, &cfd, 0)) != 0)
		goto bad;
	if ((err = fd_install(p, sfp, &sfd, 0)) != 0) {
		fdclose(p, cfd);
		cfp = NULL;
		goto bad;
	}
	ptm->cfd = cfd;
	ptm->sfd = sfd;
	memcpy(ptm->cn, pti->pt_pn, sizeof(ptm->cn));
	memcpy(ptm->sn, pti->pt_sn, sizeof(ptm->sn));
	return 0;
bad:
	if (sfp)
		frele(sfp, p);
	if (cfp)
		frele(cfp, p);
	return err;
}

static const struct cdevsw ptm_sw = {
	"ptm", NULL, NULL, NULL, NULL, ptmioctl, NULL, NULL, NULL
};

/* After /dev is mounted. */
void
ptyinit(void)
{
	struct tty *tp = malloc(sizeof(*tp), M_TEMP, M_WAITOK);

	tty_setup(tp, NULL, NULL);
	pty_deftermios = tp->t_termios;
	free(tp, M_TEMP, sizeof(*tp));
	cdev_register(CDEV_PTS, &pts_sw);
	cdev_register(CDEV_PTC, &ptc_sw);
	cdev_register(CDEV_PTM, &ptm_sw);
	make_node("/dev/ptm", VCHR, 0666, makedev(CDEV_PTM, 0));
}
