/*
 * Named pipes.  A VFIFO vnode of any file system gets a ring buffer on
 * its first open; vfs_vnops.c sends opens, reads, writes, polls and
 * closes of VFIFO vnodes here instead of to the file system, so FFS and
 * tmpfs only store the node.  Open follows POSIX (and OpenBSD's
 * fifofs): a reader waits for a writer and a writer for a reader,
 * unless O_NONBLOCK, where a lone writer gets ENXIO.
 */
#include <sys/systm.h>
#include <sys/malloc.h>
#include <sys/proc.h>
#include <sys/file.h>
#include <sys/vnode.h>
#include <sys/uio.h>
#include <sys/poll.h>
#include <sys/filio.h>
#include <sys/signal.h>
#include <sys/syslimits.h>
#include <sys/fcntl.h>
#include <sys/sigio.h>
#include <sys/rwlock.h>
#include <sys/event.h>
#include <machine/cpu.h>

#define FIFO_SIZE	16384

/* FIOASYNC/O_ASYNC per direction, like pipes */
#define FI_ASYNC_R	0x01
#define FI_ASYNC_W	0x02

struct fifoinfo {
	char		*fi_buf;
	size_t		 fi_head, fi_len;	/* read position, bytes queued */
	int		 fi_readers, fi_writers;
	u_int		 fi_rgen, fi_wgen;	/* bumped on each open, so a
						   sleeper sees a peer that
						   came and went */
	u_int		 fi_async;
	struct sigio_ref	 fi_rsigio,	/* F_SETOWN on a read fd */
				 fi_wsigio;	/* F_SETOWN on a write fd */
};

/*
 * All FIFO state (every vnode's v_fifoinfo and buffer) is under one
 * sleeping lock, fifo_lock, which is also the klist lock of FIFO vnodes.
 * It is held across a read's or write's copy to or from user memory
 * (fifo_lock -> address-space lock) and released while waiting.  FIFOs
 * are rare and short-lived enough that one lock for all of them costs
 * nothing measurable.
 */
struct rwlock fifo_lock = RWLOCK_INITIALIZER("fifo");

#define FIFO_KNOTE(vp)	knote_locked(&(vp)->v_klist, 0)

/* fcntl(2) F_SETOWN/FIOSETOWN target for this descriptor's direction */
struct sigio_ref *
fifo_sigio(struct vnode *vp, int fflag)
{
	struct fifoinfo *fi;
	struct sigio_ref *sir = NULL;

	/* the record lives as long as the descriptor asking keeps it open */
	rw_enter_write(&fifo_lock);
	if ((fi = vp->v_fifoinfo) != NULL)
		sir = (fflag & FWRITE) && !(fflag & FREAD) ?
		    &fi->fi_wsigio : &fi->fi_rsigio;
	rw_exit_write(&fifo_lock);
	return sir;
}

void
fifo_setasync(struct vnode *vp, int fflag, int on)
{
	struct fifoinfo *fi;
	u_int bit;

	rw_enter_write(&fifo_lock);
	if ((fi = vp->v_fifoinfo) != NULL) {
		bit = (fflag & FWRITE) && !(fflag & FREAD) ? FI_ASYNC_W :
		    FI_ASYNC_R;
		if (on)
			fi->fi_async |= bit;
		else
			fi->fi_async &= ~bit;
	}
	rw_exit_write(&fifo_lock);
}

static void
fifo_notify(struct fifoinfo *fi, u_int async, struct sigio_ref *sir)
{
	if ((fi->fi_async & async) && sir->sir_sigio != NULL)
		pgsigio(sir, SIGIO, 0);
}

/* fifo_lock held; nfi is a fresh one to use if the vnode has none */
static struct fifoinfo *
fifo_get(struct vnode *vp, struct fifoinfo **nfi)
{
	struct fifoinfo *fi = vp->v_fifoinfo;

	if (fi == NULL) {
		fi = *nfi;
		*nfi = NULL;
		vp->v_fifoinfo = fi;
		sigio_init(&fi->fi_rsigio);
		sigio_init(&fi->fi_wsigio);
	}
	return fi;
}

/*
 * fifo_lock held.  Without readers and writers the buffer goes; returns
 * it for the caller to free after unlocking (sigio_free takes the
 * process tree lock, which is fine under fifo_lock, but free can wait).
 */
static struct fifoinfo *
fifo_put(struct vnode *vp)
{
	struct fifoinfo *fi = vp->v_fifoinfo;

	if (fi && fi->fi_readers == 0 && fi->fi_writers == 0) {
		vp->v_fifoinfo = NULL;
		return fi;
	}
	return NULL;
}

static void
fifo_free(struct fifoinfo *fi)
{
	if (fi == NULL)
		return;
	sigio_free(&fi->fi_rsigio);
	sigio_free(&fi->fi_wsigio);
	free(fi->fi_buf, M_DEVBUF, FIFO_SIZE);
	free(fi, M_DEVBUF, sizeof(*fi));
}

int
fifo_open(struct vnode *vp, int fmode, struct proc *p)
{
	struct fifoinfo *fi, *nfi = NULL, *dead = NULL;
	u_int gen;
	int err = 0;

	if ((fmode & (FREAD | FWRITE)) == 0)
		return EINVAL;
	if (vp->v_fifoinfo == NULL) {	/* allocate unlocked: may sleep */
		nfi = malloc(sizeof(*nfi), M_DEVBUF, M_WAITOK | M_ZERO);
		nfi->fi_buf = malloc(FIFO_SIZE, M_DEVBUF, M_WAITOK);
	}
	rw_enter_write(&fifo_lock);
	if (vp->v_fifoinfo == NULL && nfi == NULL) {
		/* went away while we looked: allocate after all */
		rw_exit_write(&fifo_lock);
		return fifo_open(vp, fmode, p);
	}
	fi = fifo_get(vp, &nfi);
	if (fmode & FREAD) {
		fi->fi_readers++;
		fi->fi_rgen++;
		wakeup(&fi->fi_writers);	/* writers waiting in open */
		FIFO_KNOTE(vp);
	}
	if (fmode & FWRITE) {
		if ((fmode & FNONBLOCK) && fi->fi_readers == 0) {
			dead = fifo_put(vp);
			err = ENXIO;
			goto out;
		}
		fi->fi_writers++;
		fi->fi_wgen++;
		wakeup(&fi->fi_readers);
		FIFO_KNOTE(vp);
	}
	if ((fmode & (FREAD | FWRITE)) == FREAD && !(fmode & FNONBLOCK)) {
		gen = fi->fi_wgen;
		while (fi->fi_writers == 0 && fi->fi_wgen == gen) {
			err = rwsleep(&fi->fi_readers, &fifo_lock, PCATCH,
			    "fifoor", 0);
			if (err) {
				fi->fi_readers--;
				wakeup(fi);
				FIFO_KNOTE(vp);
				dead = fifo_put(vp);
				goto out;
			}
		}
	}
	if ((fmode & (FREAD | FWRITE)) == FWRITE) {
		gen = fi->fi_rgen;
		while (fi->fi_readers == 0 && fi->fi_rgen == gen) {
			err = rwsleep(&fi->fi_writers, &fifo_lock, PCATCH,
			    "fifoow", 0);
			if (err) {
				fi->fi_writers--;
				wakeup(fi);
				FIFO_KNOTE(vp);
				dead = fifo_put(vp);
				goto out;
			}
		}
	}
out:
	rw_exit_write(&fifo_lock);
	fifo_free(dead);
	if (nfi != NULL) {		/* another open set one up first */
		free(nfi->fi_buf, M_DEVBUF, FIFO_SIZE);
		free(nfi, M_DEVBUF, sizeof(*nfi));
	}
	return err;
}

int
fifo_close(struct vnode *vp, int fflag, struct proc *p)
{
	struct fifoinfo *fi, *dead;
	int freer = 0, freew = 0;

	rw_enter_write(&fifo_lock);
	if ((fi = vp->v_fifoinfo) == NULL) {
		rw_exit_write(&fifo_lock);
		return 0;
	}
	if (fflag & FREAD) {
		fi->fi_readers--;
		freer = fi->fi_readers == 0;
		/* writers see POLLERR */
		fifo_notify(fi, FI_ASYNC_W, &fi->fi_wsigio);
	}
	if (fflag & FWRITE) {
		fi->fi_writers--;
		freew = fi->fi_writers == 0;
		/* readers see EOF */
		fifo_notify(fi, FI_ASYNC_R, &fi->fi_rsigio);
	}
	wakeup(fi);
	FIFO_KNOTE(vp);
	dead = fifo_put(vp);
	if (dead == NULL) {
		/* SIGIO owners of a direction nobody has open any more */
		if (freer)
			sigio_free(&fi->fi_rsigio);
		if (freew)
			sigio_free(&fi->fi_wsigio);
	}
	rw_exit_write(&fifo_lock);
	fifo_free(dead);
	return 0;
}

int
fifo_read(struct vnode *vp, struct uio *uio, int ioflag)
{
	struct fifoinfo *fi;
	int err = 0, got = 0;

	rw_enter_write(&fifo_lock);
	if ((fi = vp->v_fifoinfo) == NULL) {
		err = EBADF;
		goto out;
	}
	while (fi->fi_len == 0) {
		if (fi->fi_writers == 0)
			goto out;		/* EOF */
		if (ioflag & IO_NDELAY) {
			err = EAGAIN;
			goto out;
		}
		if ((err = rwsleep(fi, &fifo_lock, PCATCH, "fiford", 0)) != 0)
			goto out;
		if ((fi = vp->v_fifoinfo) == NULL)
			goto out;
	}
	while (uio->uio_resid > 0 && fi->fi_len > 0) {
		size_t n = MIN(fi->fi_len, FIFO_SIZE - fi->fi_head);
		n = MIN(n, uio->uio_resid);
		if ((err = uiomove(fi->fi_buf + fi->fi_head, n, uio)) != 0)
			break;
		fi->fi_head = (fi->fi_head + n) % FIFO_SIZE;
		fi->fi_len -= n;
		got = 1;
	}
	if (fi->fi_len == 0)
		fi->fi_head = 0;
	if (got) {
		wakeup(fi);
		fifo_notify(fi, FI_ASYNC_W, &fi->fi_wsigio);	/* space freed */
	}
	FIFO_KNOTE(vp);
out:
	rw_exit_write(&fifo_lock);
	return err;
}

int
fifo_write(struct vnode *vp, struct uio *uio, int ioflag)
{
	struct fifoinfo *fi;
	size_t orig = uio->uio_resid;
	int err = 0, sigpipe = 0;

	rw_enter_write(&fifo_lock);
	if ((fi = vp->v_fifoinfo) == NULL) {
		err = EBADF;
		goto out;
	}
	while (uio->uio_resid > 0) {
		if (fi->fi_readers == 0) {
			sigpipe = 1;
			err = EPIPE;
			goto out;
		}
		size_t space = FIFO_SIZE - fi->fi_len;
		/* PIPE_BUF atomicity: small writes wait for room */
		if (space == 0 || (uio->uio_resid <= PIPE_BUF &&
		    space < uio->uio_resid)) {
			if (ioflag & IO_NDELAY) {
				err = uio->uio_resid == orig ? EAGAIN : 0;
				break;
			}
			wakeup(fi);
			FIFO_KNOTE(vp);
			if ((err = rwsleep(fi, &fifo_lock, PCATCH, "fifowr",
			    0)) != 0) {
				if (uio->uio_resid != orig)
					err = 0;
				break;
			}
			if ((fi = vp->v_fifoinfo) == NULL) {
				err = EPIPE;
				goto out;
			}
			continue;
		}
		size_t tail = (fi->fi_head + fi->fi_len) % FIFO_SIZE;
		size_t n = MIN(space, FIFO_SIZE - tail);
		n = MIN(n, uio->uio_resid);
		if ((err = uiomove(fi->fi_buf + tail, n, uio)) != 0)
			break;
		fi->fi_len += n;
		wakeup(fi);
		FIFO_KNOTE(vp);
	}
	if (uio->uio_resid != orig)
		fifo_notify(fi, FI_ASYNC_R, &fi->fi_rsigio);	/* data arrived */
out:
	rw_exit_write(&fifo_lock);
	if (sigpipe)
		psignal(curproc, SIGPIPE);
	return err;
}

int
fifo_poll(struct vnode *vp, int fflag, int events, struct proc *p)
{
	struct fifoinfo *fi;
	int rev = 0;

	rw_enter_write(&fifo_lock);
	if ((fi = vp->v_fifoinfo) == NULL) {
		rw_exit_write(&fifo_lock);
		return POLLNVAL;
	}
	if ((fflag & FREAD) && (events & (POLLIN | POLLRDNORM)) &&
	    (fi->fi_len > 0 || fi->fi_writers == 0))
		rev |= events & (POLLIN | POLLRDNORM);
	if ((fflag & FREAD) && fi->fi_writers == 0 && !(fflag & FWRITE))
		rev |= POLLHUP;
	if ((fflag & FWRITE) && (events & (POLLOUT | POLLWRNORM)) &&
	    (FIFO_SIZE - fi->fi_len >= PIPE_BUF || fi->fi_readers == 0))
		rev |= events & (POLLOUT | POLLWRNORM);
	if ((fflag & FWRITE) && fi->fi_readers == 0)
		rev |= POLLERR;
	if (rev == 0)
		selrecord(&vp->v_klist.kl_sel);
	rw_exit_write(&fifo_lock);
	return rev;
}

int
fifo_ioctl(struct vnode *vp, u_long cmd, void *data, int fflag)
{
	switch (cmd) {
	case FIONREAD:
		rw_enter_write(&fifo_lock);
		*(int *)data = vp->v_fifoinfo ? (int)((struct fifoinfo *)
		    vp->v_fifoinfo)->fi_len : 0;
		rw_exit_write(&fifo_lock);
		return 0;
	case FIONBIO:
		return 0;
	case FIOASYNC:
		fifo_setasync(vp, fflag, *(int *)data);
		return 0;
	case FIOSETOWN: {
		struct sigio_ref *sir = fifo_sigio(vp, fflag);

		if (sir == NULL)
			return ENOTTY;
		return sigio_setown(sir, cmd, data);
	}
	case FIOGETOWN: {
		struct sigio_ref *sir = fifo_sigio(vp, fflag);

		if (sir != NULL)
			sigio_getown(sir, cmd, data);
		else
			*(int *)data = 0;
		return 0;
	}
	}
	return ENOTTY;
}

/*
 * kqueue on a FIFO: the knotes hang on the vnode's klist (the fifoinfo
 * comes and goes with opens), whose lock is fifo_lock; every wakeup
 * above also posts to it.
 */
static void
filt_fifodetach(struct knote *kn)
{
	struct vnode *vp = kn->kn_fp->f_data;

	klist_remove(&vp->v_klist, kn);
}

static int
filt_fiforead(struct knote *kn, long hint)
{
	struct vnode *vp = kn->kn_fp->f_data;
	struct fifoinfo *fi = vp->v_fifoinfo;

	if (fi == NULL) {
		kn->kn_flags |= EV_EOF;
		return 1;
	}
	kn->kn_data = fi->fi_len;
	if (fi->fi_writers == 0) {
		kn->kn_flags |= EV_EOF;
		return 1;
	}
	kn->kn_flags &= ~EV_EOF;
	return kn->kn_data > 0;
}

static int
filt_fifowrite(struct knote *kn, long hint)
{
	struct vnode *vp = kn->kn_fp->f_data;
	struct fifoinfo *fi = vp->v_fifoinfo;

	if (fi == NULL || fi->fi_readers == 0) {
		kn->kn_data = 0;
		kn->kn_flags |= EV_EOF;
		return 1;
	}
	kn->kn_data = FIFO_SIZE - fi->fi_len;
	return kn->kn_data >= PIPE_BUF;
}

static int
filt_fifomodify(struct kevent *kev, struct knote *kn)
{
	int active;

	rw_enter_write(&fifo_lock);
	active = knote_modify(kev, kn);
	rw_exit_write(&fifo_lock);
	return active;
}

static int
filt_fifoprocess(struct knote *kn, struct kevent *kev)
{
	int active;

	rw_enter_write(&fifo_lock);
	active = knote_process(kn, kev);
	rw_exit_write(&fifo_lock);
	return active;
}

static const struct filterops fifo_rfiltops = {
	.f_flags = FILTEROP_ISFD | FILTEROP_MPSAFE,
	.f_detach = filt_fifodetach, .f_event = filt_fiforead,
	.f_modify = filt_fifomodify, .f_process = filt_fifoprocess,
};
static const struct filterops fifo_wfiltops = {
	.f_flags = FILTEROP_ISFD | FILTEROP_MPSAFE,
	.f_detach = filt_fifodetach, .f_event = filt_fifowrite,
	.f_modify = filt_fifomodify, .f_process = filt_fifoprocess,
};

int
fifo_kqfilter(struct vnode *vp, int fflag, struct knote *kn)
{
	switch (kn->kn_filter) {
	case EVFILT_READ:
		if (!(fflag & FREAD))
			return EINVAL;
		kn->kn_fop = &fifo_rfiltops;
		break;
	case EVFILT_WRITE:
		if (!(fflag & FWRITE))
			return EINVAL;
		kn->kn_fop = &fifo_wfiltops;
		break;
	default:
		return EINVAL;
	}
	klist_insert(&vp->v_klist, kn);
	return 0;
}
