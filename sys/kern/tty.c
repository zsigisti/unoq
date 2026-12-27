/*
 * Terminal line discipline (termios).  Interrupt handlers only append
 * raw bytes to t_rawq; a kernel thread runs the discipline under the
 * terminal's t_lock: canonical editing, echo, ISIG signals, input mapping.
 */
#include <sys/systm.h>
#include <sys/malloc.h>
#include <sys/proc.h>
#include <sys/tty.h>
#include <sys/uio.h>
#include <sys/file.h>
#include <sys/fcntl.h>
#include <sys/filio.h>
#include <sys/poll.h>
#include <sys/signal.h>
#include <sys/lock.h>
#include <sys/mutex.h>
#include <dev/uart/uart.h>
#include <sys/vnode.h>
#include <sys/filedesc.h>
#include <sys/stat.h>
#include <machine/cpu.h>

#define TTYDEF_CC_INIT { \
	[VEOF] = CEOF, [VEOL] = _POSIX_VDISABLE, [VEOL2] = _POSIX_VDISABLE, \
	[VERASE] = 0x7f, [VWERASE] = CWERASE, [VKILL] = CKILL, \
	[VREPRINT] = CREPRINT, [VINTR] = CINTR, [VQUIT] = CQUIT, \
	[VSUSP] = CSUSP, [VDSUSP] = CDSUSP, [VSTART] = CSTART, \
	[VSTOP] = CSTOP, [VLNEXT] = CLNEXT, [VDISCARD] = CDISCARD, \
	[VMIN] = CMIN, [VTIME] = CTIME, [VSTATUS] = CSTATUS }

static struct tty *ttys[8];
static int nttys;

/* Hardware ttys: their raw input is moved by the ttyd thread. */
static int ttyd_work;		/* there may be some; ttyd sleeps on it */
static int lbolt_chan;

static int
q_len(struct ttyq *q)
{
	return (q->tail - q->head) % TTYQ_SIZE;
}

static int
q_put(struct ttyq *q, int c)
{
	unsigned n = (q->tail + 1) % TTYQ_SIZE;
	if (n == q->head)
		return -1;
	q->buf[q->tail] = (char)c;
	q->tail = n;
	return 0;
}

static int
q_get(struct ttyq *q)
{
	int c;
	if (q->head == q->tail)
		return -1;
	c = (unsigned char)q->buf[q->head];
	q->head = (q->head + 1) % TTYQ_SIZE;
	return c;
}

int ttyq_len(struct ttyq *q) { return q_len(q); }
int ttyq_put(struct ttyq *q, int c) { return q_put(q, c); }
int ttyq_get(struct ttyq *q) { return q_get(q); }
void ttyq_flush(struct ttyq *q) { q->head = q->tail = 0; }

/* Default state; used by pty slaves on their first open as well. */
void
tty_setup(struct tty *tp, const char *name, void (*oproc)(struct tty *, int))
{
	static const cc_t defcc[NCCS] = TTYDEF_CC_INIT;

	memset(tp, 0, sizeof(*tp));
	srw_init(&tp->t_lock, "tty");
	tp->t_name = name;
	tp->t_oproc = oproc;
	tp->t_dev = NODEV;
	tp->t_iflag = TTYDEF_IFLAG;
	tp->t_oflag = TTYDEF_OFLAG;
	tp->t_cflag = TTYDEF_CFLAG;
	tp->t_lflag = TTYDEF_LFLAG;
	memcpy(tp->t_cc, defcc, sizeof(defcc));
	tp->t_termios.c_ispeed = tp->t_termios.c_ospeed = 115200;
	tp->t_winsize.ws_row = 24;
	tp->t_winsize.ws_col = 80;
}

uint64_t	tk_nin, tk_nout;	/* characters in and out, all ttys (kern.tty) */

/* somebody may go on: a sleeper on chan, and whoever polls the terminal */
void
ttywakeup(struct tty *tp, const volatile void *chan)
{
	wakeup(chan);
	selwakeup(&tp->t_sel);
}

static void
ttyd_wakeup(void)
{
	__atomic_store_n(&ttyd_work, 1, __ATOMIC_RELEASE);
	wakeup(&ttyd_work);
}

void
tty_init(struct tty *tp, const char *name, void (*oproc)(struct tty *, int))
{
	static struct mutex ttys_mtx = MUTEX_INITIALIZER(IPL_HIGH);

	tty_setup(tp, name, oproc);
	mtx_enter(&ttys_mtx);		/* attach: never removed again */
	if (nttys < (int)nitems(ttys)) {
		ttys[nttys] = tp;
		__atomic_store_n(&nttys, nttys + 1, __ATOMIC_RELEASE);
	}
	mtx_leave(&ttys_mtx);
}

void
ttyflush(struct tty *tp, int rw)
{
	int pkt = 0;

	srw_enter(&tp->t_lock);
	if (rw & FREAD) {
		tp->t_canq.head = tp->t_canq.tail;
		tp->t_linelen = 0;
		tp->t_state &= ~TS_EOF;
		if (tp->t_start) {	/* pty: the master fills t_rawq */
			spin_lock(&tp->t_rawlock);
			tp->t_rawq.head = tp->t_rawq.tail;
			spin_unlock(&tp->t_rawlock);
		} else
			ttyd_wakeup();		/* room for held-back input */
		ttywakeup(tp, &tp->t_rawq);
		pkt |= TIOCPKT_FLUSHREAD;
	}
	if ((rw & FWRITE) && tp->t_start) {
		ttyq_flush(&tp->t_outq);
		ttywakeup(tp, &tp->t_outq);
		pkt |= TIOCPKT_FLUSHWRITE;
	}
	if (pkt && tp->t_notify)
		tp->t_notify(tp, pkt);
	srw_exit(&tp->t_lock);
}

/*
 * Carrier lost (pty master closed): the session leader and the
 * foreground group get SIGHUP, and the slave reads EOF / writes EIO.
 */
/*
 * t_pgrp/t_session, like the sessions and groups they point at, are under
 * proctree_mtx.  The foreground group of tp gets sig.
 */
void
tty_pgsignal(struct tty *tp, int sig)
{
	PROCTREE_LOCK();
	if (tp->t_pgrp)
		pgsignal(tp->t_pgrp, sig, 1);
	PROCTREE_UNLOCK();
}

void
ttyhangup(struct tty *tp)
{
	srw_enter(&tp->t_lock);
	tp->t_state |= TS_ZOMBIE;
	PROCTREE_LOCK();
	if (tp->t_session && tp->t_session->s_leader)
		prsignal(tp->t_session->s_leader, SIGHUP);
	if (tp->t_pgrp)
		pgsignal(tp->t_pgrp, SIGHUP, 1);
	PROCTREE_UNLOCK();
	ttyflush(tp, FREAD | FWRITE);
	ttywakeup(tp, &tp->t_canq);
	ttywakeup(tp, &tp->t_outq);
	srw_exit(&tp->t_lock);
}

/* Interrupt context: just queue. */
int
tty_rint(struct tty *tp, int c)
{
	int r;

	spin_lock(&tp->t_rawlock);
	r = q_put(&tp->t_rawq, c);
	spin_unlock(&tp->t_rawlock);
	ttyd_wakeup();
	return r;
}

/*
 * Flow control: raw input is only moved into the discipline while the
 * read queue can take it, so a slow reader backs up t_rawq, and a full
 * t_rawq makes the device driver stop accepting (USB: the host is NAKed).
 */
int
tty_canroom(struct tty *tp)
{
	int used = q_len(&tp->t_canq);

	if (tp->t_lflag & ICANON)
		used += tp->t_linelen;
	return used < TTYQ_SIZE - 2;
}

static void
tputc(struct tty *tp, int c)
{
	if ((tp->t_oflag & OPOST) && (tp->t_oflag & ONLCR) && c == '\n')
		tp->t_oproc(tp, '\r');
	tp->t_oproc(tp, c);
}

static void
echo(struct tty *tp, int c)
{
	if (!(tp->t_lflag & ECHO)) {
		if (c == '\n' && (tp->t_lflag & ECHONL))
			tputc(tp, '\n');
		return;
	}
	if ((tp->t_lflag & ECHOCTL) && c < 0x20 && c != '\n' && c != '\t') {
		tp->t_oproc(tp, '^');
		tp->t_oproc(tp, c + '@');
	} else if (c == 0x7f && (tp->t_lflag & ECHOCTL)) {
		tp->t_oproc(tp, '^');
		tp->t_oproc(tp, '?');
	} else
		tputc(tp, c);
}

static void
rubout(struct tty *tp)
{
	if (tp->t_linelen == 0)
		return;
	int c = (unsigned char)tp->t_line[--tp->t_linelen];
	if (!(tp->t_lflag & ECHO))
		return;
	if (tp->t_lflag & ECHOE) {
		int w = (c < 0x20 || c == 0x7f) && (tp->t_lflag & ECHOCTL) &&
		    c != '\t' ? 2 : 1;
		while (w--) {
			tp->t_oproc(tp, '\b');
			tp->t_oproc(tp, ' ');
			tp->t_oproc(tp, '\b');
		}
	}
}

static void
tty_signal(struct tty *tp, int sig, int c)
{
	if (!(tp->t_lflag & NOFLSH))
		ttyflush(tp, FREAD | FWRITE);
	echo(tp, c);
	tty_pgsignal(tp, sig);
}

/* Run the discipline on one input character.  t_lock held. */
void
ttyinput(struct tty *tp, int c)
{
	KASSERT(srw_held_excl(&tp->t_lock));
	__atomic_fetch_add(&tk_nin, 1, __ATOMIC_RELAXED);
	tcflag_t lf = tp->t_lflag, iflag = tp->t_iflag;
	cc_t *cc = tp->t_cc;

	if (iflag & ISTRIP)
		c &= 0x7f;
	if (tp->t_lnext) {
		tp->t_lnext = 0;
		goto literal;
	}
	if ((lf & IEXTEN) && c == cc[VLNEXT] && c != _POSIX_VDISABLE) {
		tp->t_lnext = 1;
		if (lf & ECHO) {
			tp->t_oproc(tp, '^');
			tp->t_oproc(tp, '\b');
		}
		return;
	}
	if (lf & ISIG) {
		if (c == cc[VINTR] && c != _POSIX_VDISABLE) {
			tty_signal(tp, SIGINT, c);
			return;
		}
		if (c == cc[VQUIT] && c != _POSIX_VDISABLE) {
			tty_signal(tp, SIGQUIT, c);
			return;
		}
		if (c == cc[VSUSP] && c != _POSIX_VDISABLE) {
			tty_signal(tp, SIGTSTP, c);
			return;
		}
		if (c == cc[VSTATUS] && c != _POSIX_VDISABLE) {
			tty_pgsignal(tp, SIGINFO);
			return;
		}
	}
	if (iflag & IXON) {
		if (c == cc[VSTOP] && c != _POSIX_VDISABLE) {
			if (!(tp->t_state & TS_STOPPED) && tp->t_notify)
				tp->t_notify(tp, TIOCPKT_STOP);
			tp->t_state |= TS_STOPPED;
			return;
		}
		if (c == cc[VSTART] && c != _POSIX_VDISABLE) {
			if ((tp->t_state & TS_STOPPED) && tp->t_notify)
				tp->t_notify(tp, TIOCPKT_START);
			tp->t_state &= ~TS_STOPPED;
			return;
		}
	}
	if (c == '\r') {
		if (iflag & IGNCR)
			return;
		if (iflag & ICRNL)
			c = '\n';
	} else if (c == '\n' && (iflag & INLCR))
		c = '\r';

	if (lf & ICANON) {
		if (c == cc[VERASE] && c != _POSIX_VDISABLE) {
			rubout(tp);
			return;
		}
		if (c == cc[VKILL] && c != _POSIX_VDISABLE) {
			while (tp->t_linelen)
				rubout(tp);
			return;
		}
		if ((lf & IEXTEN) && c == cc[VWERASE] && c != _POSIX_VDISABLE) {
			while (tp->t_linelen &&
			    tp->t_line[tp->t_linelen - 1] == ' ')
				rubout(tp);
			while (tp->t_linelen &&
			    tp->t_line[tp->t_linelen - 1] != ' ')
				rubout(tp);
			return;
		}
		if ((lf & IEXTEN) && c == cc[VREPRINT] &&
		    c != _POSIX_VDISABLE) {
			echo(tp, c);
			tputc(tp, '\n');
			for (int i = 0; i < tp->t_linelen; i++)
				echo(tp, (unsigned char)tp->t_line[i]);
			return;
		}
		if (c == cc[VEOF] && c != _POSIX_VDISABLE) {
			/* flush the line without a newline; empty -> EOF */
			for (int i = 0; i < tp->t_linelen; i++)
				q_put(&tp->t_canq, tp->t_line[i]);
			if (tp->t_linelen == 0)
				tp->t_state |= TS_EOF;
			tp->t_linelen = 0;
			ttywakeup(tp, &tp->t_canq);
			return;
		}
literal:
		if (lf & ICANON) {
			if (tp->t_linelen < (int)sizeof(tp->t_line) - 1)
				tp->t_line[tp->t_linelen++] = (char)c;
			else if (iflag & IMAXBEL)
				tp->t_oproc(tp, '\a');
			echo(tp, c);
			if (c == '\n' || (c == cc[VEOL] &&
			    c != _POSIX_VDISABLE) || (c == cc[VEOL2] &&
			    c != _POSIX_VDISABLE)) {
				for (int i = 0; i < tp->t_linelen; i++)
					q_put(&tp->t_canq, tp->t_line[i]);
				tp->t_linelen = 0;
				ttywakeup(tp, &tp->t_canq);
			}
			return;
		}
	}
	/* non-canonical */
	if (q_put(&tp->t_canq, c) == 0)
		echo(tp, c);
	ttywakeup(tp, &tp->t_canq);
}

void
tty_process_input(struct tty *tp)
{
	int c, moved = 0;

	srw_enter(&tp->t_lock);
	while (tty_canroom(tp)) {
		spin_lock(&tp->t_rawlock);
		c = q_get(&tp->t_rawq);
		spin_unlock(&tp->t_rawlock);
		if (c < 0)
			break;
		moved = 1;
		ttyinput(tp, c);
	}
	if (moved && tp == constty && uart_rxwake)
		uart_rxwake();
	if (moved && tp->t_start)	/* echo went to t_outq */
		tp->t_start(tp);
	if (moved && tp->t_async && q_len(&tp->t_canq) > 0)
		pgsigio(&tp->t_sigio, SIGIO, 0);
	srw_exit(&tp->t_lock);
}

static int
ttyd_ready(const void *arg)
{
	return __atomic_load_n(&ttyd_work, __ATOMIC_ACQUIRE);
}

static void
ttyd(void *arg)
{
	(void)arg;
	/* tty_process_input takes each tty's t_lock */
	for (;;) {
		/* before the look: input from now on makes for another round */
		__atomic_exchange_n(&ttyd_work, 0, __ATOMIC_ACQ_REL);
		int n = __atomic_load_n(&nttys, __ATOMIC_ACQUIRE);

		for (int i = 0; i < n; i++)
			tty_process_input(ttys[i]);
		tsleep_unless(&ttyd_work, 0, "ttyin", 0, ttyd_ready, NULL);
	}
}

void
tty_kthread_start(void)
{
	kthread_create(ttyd, NULL, "ttyd");
}

/* proctree_mtx held */
static int
isbackground(struct proc *p, struct tty *tp)
{
	PROCTREE_ASSERT();
	return (p->p_p->ps_flags & PS_CONTROLT) && p->p_p->ps_pgrp &&
	    p->p_p->ps_pgrp->pg_session == tp->t_session && p->p_p->ps_pgrp != tp->t_pgrp;
}

int
ttyopen(struct tty *tp, struct proc *p, int flags)
{
	struct session *s;

	srw_enter(&tp->t_lock);
	tp->t_state |= TS_ISOPEN;
	tp->t_openers++;
	srw_exit(&tp->t_lock);
	/* session leader without a tty acquires this one */
	PROCTREE_LOCK();
	s = p->p_p->ps_pgrp ? p->p_p->ps_pgrp->pg_session : NULL;
	if (s && s->s_leader == p->p_p && s->s_ttyp == NULL &&
	    tp->t_session == NULL && !(flags & O_NOCTTY)) {
		s->s_ttyp = tp;
		tp->t_session = s;
		tp->t_pgrp = p->p_p->ps_pgrp;
		PSFLAG_SET(p->p_p, PS_CONTROLT);
	}
	PROCTREE_UNLOCK();
	return 0;
}

int
ttyclose(struct tty *tp, struct proc *p)
{
	srw_enter(&tp->t_lock);
	if (--tp->t_openers <= 0) {
		tp->t_openers = 0;
		tp->t_state &= ~TS_ISOPEN;
	}
	srw_exit(&tp->t_lock);
	return 0;
}

static int
ttread_locked(struct tty *tp, struct uio *uio, int flag)
{
	struct proc *p = curproc;
	int err, c, first = 1;
	uint64_t deadline = 0;

	for (;;) {
		PROCTREE_LOCK();
		if (isbackground(p, tp)) {
			if ((p->p_sigmask & sigmask(SIGTTIN)) ||
			    (p->p_p->ps_sigacts->ps_sigignore & sigmask(SIGTTIN)) ||
			    p->p_p->ps_pgrp->pg_jobc == 0) {
				PROCTREE_UNLOCK();
				return EIO;
			}
			pgsignal(p->p_p->ps_pgrp, SIGTTIN, 1);
			PROCTREE_UNLOCK();
			if ((err = srw_sleep(&lbolt_chan, &tp->t_lock, PCATCH,
			    "ttybg", hz)) &&
			    err != EWOULDBLOCK)
				return err;
			continue;
		}
		PROCTREE_UNLOCK();
		tty_process_input(tp);
		if ((tp->t_state & TS_ZOMBIE) && q_len(&tp->t_canq) == 0)
			return 0;		/* hung up */
		if (tp->t_state & TS_EOF) {	/* EOF marker */
			if (q_len(&tp->t_canq) == 0) {
				tp->t_state &= ~TS_EOF;
				return 0;
			}
		}
		if (q_len(&tp->t_canq) > 0)
			break;
		if (!(tp->t_lflag & ICANON)) {
			int vmin = tp->t_cc[VMIN], vtime = tp->t_cc[VTIME];
			if (vmin == 0 && vtime == 0)
				return 0;
			if (vmin == 0 && vtime > 0) {
				if (deadline == 0)
					deadline = ticks + vtime * hz / 10;
				else if (ticks >= deadline)
					return 0;
			}
		}
		if (flag & IO_NDELAY)
			return EWOULDBLOCK;
		err = srw_sleep(&tp->t_canq, &tp->t_lock, PCATCH, "ttyin",
		    deadline ? MAX(1, (int)(deadline - ticks)) : 0);
		if (err && err != EWOULDBLOCK)
			return err;
	}

	while (uio->uio_resid > 0 && (c = q_get(&tp->t_canq)) >= 0) {
		char ch = (char)c;
		if ((err = uiomove(&ch, 1, uio)) != 0)
			return err;
		if ((tp->t_lflag & ICANON) && ch == '\n')
			break;
		first = 0;
		if (!(tp->t_lflag & ICANON) && q_len(&tp->t_canq) == 0)
			break;
	}
	(void)first;
	if (q_len(&tp->t_rawq) > 0)
		ttyd_wakeup();	/* room in t_canq: resume held-back input */
	ttywakeup(tp, &tp->t_rawq);	/* pty master writers wait for that too */
	return 0;
}

/*
 * Bytes of output that fit into t_outq without dropping any: each
 * byte may become two (ONLCR), so this is half the free space.
 */
static size_t
tty_outroom(struct tty *tp)
{
	int freeb = TTYQ_SIZE - 1 - q_len(&tp->t_outq);

	return freeb > 0 ? (size_t)freeb / 2 : 0;
}

static int
ttwrite_locked(struct tty *tp, struct uio *uio, int flag)
{
	struct proc *p = curproc;
	size_t orig = uio->uio_resid;
	char buf[128];
	int err;

	if (tp->t_state & TS_ZOMBIE)
		return EIO;
	PROCTREE_LOCK();
	if (isbackground(p, tp) && (tp->t_lflag & TOSTOP) &&
	    !(p->p_sigmask & sigmask(SIGTTOU)) &&
	    !(p->p_p->ps_sigacts->ps_sigignore & sigmask(SIGTTOU))) {
		err = p->p_p->ps_pgrp->pg_jobc == 0 ? EIO : ERESTART;
		if (err == ERESTART)
			pgsignal(p->p_p->ps_pgrp, SIGTTOU, 1);
		PROCTREE_UNLOCK();
		return err;
	}
	PROCTREE_UNLOCK();
	while (uio->uio_resid > 0) {
		size_t n = MIN(sizeof(buf), uio->uio_resid);
		if (tp->t_start) {
			/* queued output: wait for the master to drain it */
			while (tty_outroom(tp) == 0) {
				tp->t_start(tp);
				if (tp->t_state & TS_ZOMBIE)
					return uio->uio_resid == orig ? EIO : 0;
				if (flag & IO_NDELAY)
					return uio->uio_resid == orig ?
					    EWOULDBLOCK : 0;
				err = srw_sleep(&tp->t_outq, &tp->t_lock,
				    PCATCH, "ttyout", 0);
				if (err)
					return uio->uio_resid == orig ? err : 0;
			}
			n = MIN(n, tty_outroom(tp));
		}
		if ((err = uiomove(buf, n, uio)) != 0)
			return err;
		for (size_t i = 0; i < n; i++)
			tputc(tp, (unsigned char)buf[i]);
		__atomic_fetch_add(&tk_nout, n, __ATOMIC_RELAXED);
	}
	if (tp->t_start)
		tp->t_start(tp);
	return 0;
}

/* job-control ioctls, proctree_mtx held; root: the caller is root */
static int
tty_jobctl(struct tty *tp, struct proc *p, u_long cmd, void *data, int root)
{
	PROCTREE_ASSERT();
	switch (cmd) {
	case TIOCGPGRP:
		if (tp->t_session == NULL || !(p->p_p->ps_flags & PS_CONTROLT) ||
		    p->p_p->ps_pgrp->pg_session != tp->t_session)
			return ENOTTY;
		*(int *)data = tp->t_pgrp ? tp->t_pgrp->pg_id : NO_PID;
		return 0;
	case TIOCSPGRP: {
		struct pgrp *pg = pgfind(*(int *)data);
		if (tp->t_session == NULL || !(p->p_p->ps_flags & PS_CONTROLT) ||
		    p->p_p->ps_pgrp->pg_session != tp->t_session)
			return ENOTTY;
		if (pg == NULL)
			return EINVAL;
		if (pg->pg_session != tp->t_session)
			return EPERM;
		tp->t_pgrp = pg;
		return 0;
	}
	case TIOCGSID:
		if (tp->t_session == NULL)
			return ENOTTY;
		*(int *)data = tp->t_session->s_sid;
		return 0;
	case TIOCSCTTY: {
		struct session *s = p->p_p->ps_pgrp->pg_session;
		if (s->s_leader != p->p_p)
			return EPERM;
		if (tp->t_session && tp->t_session != s && !root)
			return EPERM;
		if (s->s_ttyp && s->s_ttyp != tp)
			return EPERM;
		s->s_ttyp = tp;
		tp->t_session = s;
		tp->t_pgrp = p->p_p->ps_pgrp;
		PSFLAG_SET(p->p_p, PS_CONTROLT);
		return 0;
	}
	case TIOCNOTTY:
		if (!(p->p_p->ps_flags & PS_CONTROLT) ||
		    p->p_p->ps_pgrp->pg_session->s_ttyp != tp)
			return ENOTTY;
		if (p->p_p->ps_pgrp->pg_session->s_leader == p->p_p) {
			tp->t_session = NULL;
			tp->t_pgrp = NULL;
			p->p_p->ps_pgrp->pg_session->s_ttyp = NULL;
		}
		PSFLAG_CLR(p->p_p, PS_CONTROLT);
		return 0;
	}
	return ENOTTY;
}

static int
ttioctl_locked(struct tty *tp, u_long cmd, void *data, int flag, struct proc *p)
{
	switch (cmd) {
	case TIOCGETD:
		*(int *)data = TTYDISC;
		return 0;
	case TIOCGETA:
		*(struct termios *)data = tp->t_termios;
		return 0;
	case TIOCSETA:
	case TIOCSETAW:
	case TIOCSETAF:
		PROCTREE_LOCK();
		if (isbackground(p, tp) &&
		    !(p->p_sigmask & sigmask(SIGTTOU)) &&
		    !(p->p_p->ps_sigacts->ps_sigignore & sigmask(SIGTTOU))) {
			pgsignal(p->p_p->ps_pgrp, SIGTTOU, 1);
			PROCTREE_UNLOCK();
			return ERESTART;
		}
		PROCTREE_UNLOCK();
		if (cmd == TIOCSETAF)
			ttyflush(tp, FREAD);
		{
			struct termios *t = data;
			int wascanon = tp->t_lflag & ICANON;
			if (tp->t_param) {	/* hardware tty: may refuse */
				int err = tp->t_param(tp, t);
				if (err)
					return err;
			}
			tp->t_termios = *t;
			if (wascanon && !(t->c_lflag & ICANON)) {
				/* pending partial line becomes readable */
				for (int i = 0; i < tp->t_linelen; i++)
					q_put(&tp->t_canq, tp->t_line[i]);
				tp->t_linelen = 0;
			}
			/* VMIN and ICANON decide what is readable */
			ttywakeup(tp, &tp->t_canq);
		}
		return 0;
	case TIOCGWINSZ:
		*(struct winsize *)data = tp->t_winsize;
		return 0;
	case TIOCSWINSZ:
		if (memcmp(&tp->t_winsize, data, sizeof(struct winsize))) {
			tp->t_winsize = *(struct winsize *)data;
			tty_pgsignal(tp, SIGWINCH);
		}
		return 0;
	case TIOCGPGRP:
	case TIOCSPGRP:
	case TIOCGSID:
	case TIOCSCTTY:
	case TIOCNOTTY: {
		/* session and group links: all under proctree_mtx */
		int root = cmd == TIOCSCTTY ? suser(p) == 0 : 0, err;

		PROCTREE_LOCK();
		err = tty_jobctl(tp, p, cmd, data, root);
		PROCTREE_UNLOCK();
		return err;
	}
	case TIOCFLUSH: {
		int what = *(int *)data & (FREAD | FWRITE);
		ttyflush(tp, what ? what : FREAD | FWRITE);
		return 0;
	}
	case TIOCSTOP:
		if (!(tp->t_state & TS_STOPPED) && tp->t_notify)
			tp->t_notify(tp, TIOCPKT_STOP);
		tp->t_state |= TS_STOPPED;
		return 0;
	case TIOCSTART:
		if ((tp->t_state & TS_STOPPED) && tp->t_notify)
			tp->t_notify(tp, TIOCPKT_START);
		tp->t_state &= ~TS_STOPPED;
		return 0;
	case FIONREAD:
		tty_process_input(tp);
		*(int *)data = q_len(&tp->t_canq);
		return 0;
	case FIONBIO:
	case TIOCEXCL:
	case TIOCNXCL:
	case TIOCDRAIN:
		return 0;
	case FIOASYNC:
		tp->t_async = *(int *)data;
		return 0;
	case FIOSETOWN:
		return sigio_setown(&tp->t_sigio, cmd, data);
	case FIOGETOWN:
		sigio_getown(&tp->t_sigio, cmd, data);
		return 0;
	case TIOCOUTQ:
		*(int *)data = tp->t_start ? q_len(&tp->t_outq) : 0;
		return 0;
	}
	return ENOTTY;
}

static int
ttpoll_locked(struct tty *tp, int events, struct proc *p)
{
	int rev = 0;

	selrecord(&tp->t_sel);
	tty_process_input(tp);
	if (tp->t_state & TS_ZOMBIE)
		return POLLHUP | (events & (POLLIN | POLLRDNORM));
	if (events & (POLLIN | POLLRDNORM))
		if (q_len(&tp->t_canq) > 0 || (tp->t_state & TS_EOF) ||
		    (!(tp->t_lflag & ICANON) && tp->t_cc[VMIN] == 0))
			rev |= events & (POLLIN | POLLRDNORM);
	if ((events & (POLLOUT | POLLWRNORM)) &&
	    (tp->t_start == NULL || tty_outroom(tp) > 0))
		rev |= events & (POLLOUT | POLLWRNORM);
	return rev;
}

/* entry points: the discipline under t_lock */
int
ttread(struct tty *tp, struct uio *uio, int flag)
{
	int err;

	srw_enter(&tp->t_lock);
	err = ttread_locked(tp, uio, flag);
	srw_exit(&tp->t_lock);
	return err;
}

int
ttwrite(struct tty *tp, struct uio *uio, int flag)
{
	int err;

	srw_enter(&tp->t_lock);
	err = ttwrite_locked(tp, uio, flag);
	srw_exit(&tp->t_lock);
	return err;
}

int
ttioctl(struct tty *tp, u_long cmd, void *data, int flag, struct proc *p)
{
	int err;

	srw_enter(&tp->t_lock);
	err = ttioctl_locked(tp, cmd, data, flag, p);
	srw_exit(&tp->t_lock);
	return err;
}

int
ttpoll(struct tty *tp, int events, struct proc *p)
{
	int rev;

	srw_enter(&tp->t_lock);
	rev = ttpoll_locked(tp, events, p);
	srw_exit(&tp->t_lock);
	return rev;
}

/*
 * revoke(2) for a terminal: every open file on the device, in every
 * process, is closed underneath its descriptor, which stays allocated
 * but reads EOF and fails everything else (OpenBSD's deadfs).  Used when
 * a session leader on a pty exits, so a later session cannot share the
 * terminal with leftovers of the old one, and so the master sees EOF.
 */
static int dead_read(struct file *fp, struct uio *uio, int f) { return 0; }
static int dead_write(struct file *fp, struct uio *uio, int f) { return EIO; }
static int
dead_ioctl(struct file *fp, u_long cmd, void *data, struct proc *p)
{
	return cmd == FIONBIO || cmd == FIOASYNC ? 0 : ENOTTY;
}
static int dead_poll(struct file *fp, int ev, struct proc *p) { return POLLHUP; }
static int dead_stat(struct file *fp, struct stat *sb, struct proc *p)
{
	return EBADF;
}
static int dead_close(struct file *fp, struct proc *p) { return 0; }

static int
filt_dead(struct knote *kn, long hint)
{
	kn->kn_data = 0;
	kn->kn_flags |= (EV_EOF | EV_ONESHOT);
	return 1;
}
static void filt_deaddetach(struct knote *kn) { }
static const struct filterops dead_filtops_tty = {
	.f_flags = FILTEROP_ISFD | FILTEROP_MPSAFE, .f_detach = filt_deaddetach,
	.f_event = filt_dead,
};
static int
dead_kqfilter(struct file *fp, struct knote *kn)
{
	kn->kn_fop = &dead_filtops_tty;
	return 0;
}

static const struct fileops deadops = {
	dead_read, dead_write, dead_ioctl, dead_poll, dead_stat, dead_close,
	dead_kqfilter
};

void
ttyrevoke(dev_t dev, struct proc *cp)
{
	struct process *pr;
	struct file *fp;
	struct vnode *vp;
	int nmax = 1024, n = 0;
	struct process **prs = mallocarray(nmax, sizeof(*prs), M_TEMP,
	    M_WAITOK);
	struct filedesc **fdps = mallocarray(nmax, sizeof(*fdps), M_TEMP,
	    M_WAITOK);

	/*
	 * Threads share their process's table: one pass per process.  The
	 * tables are held and gone through under their fdplock (the close
	 * sleeps), as knote_fdclose wants.
	 */
	PROCTREE_LOCK();
	LIST_FOREACH(pr, &allprocess, ps_list) {
		if (n == nmax)
			break;
		mtx_enter(&pr->ps_mtx);
		if (pr->ps_fd != NULL) {
			fdhold(pr->ps_fd);
			fdps[n] = pr->ps_fd;
			process_hold(pr);
			prs[n++] = pr;
		}
		mtx_leave(&pr->ps_mtx);
	}
	PROCTREE_UNLOCK();
	for (int j = 0; j < n; j++) {
		struct filedesc *fdp = fdps[j];

		fdplock(fdp);
		for (int i = 0; i <= fdp->fd_lastfile; i++) {
			if ((fp = fd_slot(fdp, i)) == NULL ||
			    fp->f_type != DTYPE_VNODE)
				continue;
			vp = fp->f_data;
			if (vp->v_type != VCHR || vp->v_rdev != dev)
				continue;
			/* knotes on it would outlive its vnode: drop them */
			knote_fdclose_table(fdp, cp, i);
			fp->f_ops->fo_close(fp, cp);
			fp->f_ops = &deadops;
			fp->f_data = NULL;
			fp->f_type = 0;	/* no vnode behind it any more */
		}
		fdpunlock(fdp);
		fdrele(fdp);
		process_rele(prs[j]);
	}
	free(prs, M_TEMP, nmax * sizeof(*prs));
	free(fdps, M_TEMP, nmax * sizeof(*fdps));
}
