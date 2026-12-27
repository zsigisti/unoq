/*
 * Pipes: a 16 KiB ring per direction-less pipe object, two file ends.
 *
 * Each pipe has one sleeping lock, pp->lock, held across the whole read
 * or write (including the copy from or to user memory, which may fault:
 * pipe lock -> address-space lock) and released while waiting for data
 * or room.  It also locks the klist (klist_init_rwlock), so filters run
 * under it, and the reader/writer counts and async flags.
 *
 * Whoever is woken needs the lock at once, so the other side is woken after
 * it is free, and only if somebody sleeps there: a wakeup() costs a trip
 * through the scheduler's lock even when nobody does.
 */
#include <sys/systm.h>
#include <sys/malloc.h>
#include <sys/proc.h>
#include <sys/file.h>
#include <sys/filedesc.h>
#include <sys/uio.h>
#include <sys/stat.h>
#include <sys/poll.h>
#include <sys/filio.h>
#include <sys/signal.h>
#include <sys/vnode.h>
#include <sys/syslimits.h>
#include <sys/fcntl.h>
#include <sys/sigio.h>
#include <sys/event.h>
#include <sys/rwlock.h>
#include <machine/cpu.h>

#define PIPE_SIZE	16384

/* FIOASYNC/O_ASYNC per direction: readers want SIGIO on data/EOF,
 * writers on freed space/peer close */
#define PIPE_ASYNC_R	0x01
#define PIPE_ASYNC_W	0x02

struct pipe {
	struct rwlock	 lock;
	char		*buf;
	size_t		 head, len;	/* read position, bytes queued */
	int		 readers, writers;
	int		 rsleep, wsleep; /* asleep, on these addresses */
	ino_t		 ino;
	struct timespec	 ctime;
	struct klist	 klist;		/* kqueue: both ends */
	u_int		 async;
	struct sigio_ref	 rsigio,	/* F_SETOWN on the read end */
			 wsigio;	/* F_SETOWN on the write end */
};

/* fcntl(2) F_SETOWN/FIOSETOWN target for this descriptor's direction */
struct sigio_ref *
pipe_sigio(struct file *fp)
{
	struct pipe *pp = fp->f_data;

	return (fp->f_flag & FWRITE) && !(fp->f_flag & FREAD) ?
	    &pp->wsigio : &pp->rsigio;
}

void
pipe_setasync(struct file *fp, int on)
{
	struct pipe *pp = fp->f_data;
	u_int bit = (fp->f_flag & FWRITE) && !(fp->f_flag & FREAD) ?
	    PIPE_ASYNC_W : PIPE_ASYNC_R;

	rw_enter_write(&pp->lock);
	if (on)
		pp->async |= bit;
	else
		pp->async &= ~bit;
	rw_exit_write(&pp->lock);
}

static void
pipe_notify(struct pipe *pp, u_int async, struct sigio_ref *sir)
{
	if ((pp->async & async) && sir->sir_sigio != NULL)
		pgsigio(sir, SIGIO, 0);
}

static ino_t pipe_ino = 1;		/* atomic */

static int
pipe_read(struct file *fp, struct uio *uio, int flags)
{
	struct pipe *pp = fp->f_data;
	int err = 0, got = 0, wake;

	rw_enter_write(&pp->lock);
	while (pp->len == 0) {
		if (pp->writers == 0)
			goto out;
		if (fp->f_flag & FNONBLOCK) {
			err = EAGAIN;
			goto out;
		}
		pp->rsleep++;
		err = rwsleep(&pp->rsleep, &pp->lock, PCATCH, "piperd", 0);
		pp->rsleep--;
		if (err != 0)
			goto out;
	}
	while (uio->uio_resid > 0 && pp->len > 0) {
		size_t n = MIN(pp->len, PIPE_SIZE - pp->head);
		n = MIN(n, uio->uio_resid);
		if ((err = uiomove(pp->buf + pp->head, n, uio)) != 0)
			break;
		pp->head = (pp->head + n) % PIPE_SIZE;
		pp->len -= n;
		got = 1;
	}
	if (got) {
		knote_locked(&pp->klist, 0);
		pipe_notify(pp, PIPE_ASYNC_W, &pp->wsigio);	/* space freed */
	}
out:
	wake = got && pp->wsleep > 0;
	rw_exit_write(&pp->lock);
	if (wake)
		wakeup(&pp->wsleep);
	return err;
}

static int
pipe_write(struct file *fp, struct uio *uio, int flags)
{
	struct pipe *pp = fp->f_data;
	size_t orig = uio->uio_resid;
	int err = 0, sigpipe = 0, wake;

	rw_enter_write(&pp->lock);
	while (uio->uio_resid > 0) {
		if (pp->readers == 0) {
			sigpipe = 1;
			err = EPIPE;
			break;
		}
		size_t space = PIPE_SIZE - pp->len;
		/* PIPE_BUF atomicity: small writes wait for room */
		if (space == 0 || (uio->uio_resid <= PIPE_BUF &&
		    space < uio->uio_resid)) {
			if (fp->f_flag & FNONBLOCK) {
				err = uio->uio_resid == orig ? EAGAIN : 0;
				break;
			}
			if (pp->rsleep > 0)
				wakeup(&pp->rsleep);
			pp->wsleep++;
			err = rwsleep(&pp->wsleep, &pp->lock, PCATCH, "pipewr",
			    0);
			pp->wsleep--;
			if (err != 0) {
				if (uio->uio_resid != orig)
					err = 0;
				break;
			}
			continue;
		}
		size_t tail = (pp->head + pp->len) % PIPE_SIZE;
		size_t n = MIN(space, PIPE_SIZE - tail);
		n = MIN(n, uio->uio_resid);
		if ((err = uiomove(pp->buf + tail, n, uio)) != 0)
			break;
		pp->len += n;
		knote_locked(&pp->klist, 0);
	}
	if (uio->uio_resid != orig)
		pipe_notify(pp, PIPE_ASYNC_R, &pp->rsigio);	/* data arrived */
	wake = pp->len > 0 && pp->rsleep > 0;
	rw_exit_write(&pp->lock);
	if (wake)
		wakeup(&pp->rsleep);
	if (sigpipe)
		ptsignal(curproc, SIGPIPE, STHREAD);
	return err;
}

static int
pipe_ioctl(struct file *fp, u_long cmd, void *data, struct proc *p)
{
	struct pipe *pp = fp->f_data;

	switch (cmd) {
	case FIONREAD:
		*(int *)data = (int)__atomic_load_n(&pp->len, __ATOMIC_RELAXED);
		return 0;
	case FIONBIO:
		return 0;
	case FIOASYNC:
		pipe_setasync(fp, *(int *)data);
		return 0;
	case FIOSETOWN:
		return sigio_setown(pipe_sigio(fp), cmd, data);
	case FIOGETOWN:
		sigio_getown(pipe_sigio(fp), cmd, data);
		return 0;
	}
	return ENOTTY;
}

static int
pipe_poll(struct file *fp, int events, struct proc *p)
{
	struct pipe *pp = fp->f_data;
	int rev = 0;

	rw_enter_write(&pp->lock);
	if ((events & (POLLIN | POLLRDNORM)) && (pp->len > 0 ||
	    pp->writers == 0))
		rev |= events & (POLLIN | POLLRDNORM);
	if (pp->writers == 0 && (fp->f_flag & FREAD))
		rev |= POLLHUP;
	if ((events & (POLLOUT | POLLWRNORM)) && (PIPE_SIZE - pp->len >=
	    PIPE_BUF || pp->readers == 0))
		rev |= events & (POLLOUT | POLLWRNORM);
	if (pp->readers == 0 && (fp->f_flag & FWRITE))
		rev |= POLLERR;
	if (rev == 0)
		selrecord(&pp->klist.kl_sel);
	rw_exit_write(&pp->lock);
	return rev;
}

static int
pipe_stat(struct file *fp, struct stat *sb, struct proc *p)
{
	struct pipe *pp = fp->f_data;

	memset(sb, 0, sizeof(*sb));
	sb->st_mode = S_IFIFO | 0600;
	sb->st_blksize = PIPE_SIZE;
	sb->st_size = pp->len;
	sb->st_ino = pp->ino;
	sb->st_uid = p->p_ucred->cr_uid;
	sb->st_gid = p->p_ucred->cr_gid;
	sb->st_atim = sb->st_mtim = sb->st_ctim = pp->ctime;
	return 0;
}

static int
pipe_close(struct file *fp, struct proc *p)
{
	struct pipe *pp = fp->f_data;
	int last;

	rw_enter_write(&pp->lock);
	if (fp->f_flag & FREAD)
		pp->readers--;
	if (fp->f_flag & FWRITE)
		pp->writers--;
	wakeup(&pp->rsleep);
	wakeup(&pp->wsleep);
	knote_locked(&pp->klist, 0);	/* the other end sees EOF */
	if (fp->f_flag & FREAD && pp->writers > 0)
		pipe_notify(pp, PIPE_ASYNC_W, &pp->wsigio);	/* POLLERR */
	if (fp->f_flag & FWRITE && pp->readers > 0)
		pipe_notify(pp, PIPE_ASYNC_R, &pp->rsigio);	/* EOF/HUP */
	last = pp->readers == 0 && pp->writers == 0;
	rw_exit_write(&pp->lock);
	/* sigio_free takes the process tree lock: outside the pipe's */
	if (fp->f_flag & FREAD)
		sigio_free(&pp->rsigio);	/* no read end left to own it */
	if (fp->f_flag & FWRITE)
		sigio_free(&pp->wsigio);
	if (last) {
		sigio_free(&pp->rsigio);
		sigio_free(&pp->wsigio);
		klist_free(&pp->klist);
		free(pp->buf, M_DEVBUF, PIPE_SIZE);
		free(pp, M_DEVBUF, sizeof(*pp));
	}
	return 0;
}

/* kqueue: one klist per pipe; each filter checks its own direction */
static void
filt_pipedetach(struct knote *kn)
{
	struct pipe *pp = kn->kn_fp->f_data;

	klist_remove(&pp->klist, kn);	/* takes pp->lock */
}

/* MP-safe filters: f_event runs under pp->lock (the klist's lock) */
static int
filt_pipemodify(struct kevent *kev, struct knote *kn)
{
	struct pipe *pp = kn->kn_fp->f_data;
	int active;

	rw_enter_write(&pp->lock);
	active = knote_modify(kev, kn);
	rw_exit_write(&pp->lock);
	return active;
}

static int
filt_pipeprocess(struct knote *kn, struct kevent *kev)
{
	struct pipe *pp = kn->kn_fp->f_data;
	int active;

	rw_enter_write(&pp->lock);
	active = knote_process(kn, kev);
	rw_exit_write(&pp->lock);
	return active;
}

static int
filt_piperead(struct knote *kn, long hint)
{
	struct pipe *pp = kn->kn_fp->f_data;

	kn->kn_data = pp->len;
	if (pp->writers == 0) {
		kn->kn_flags |= EV_EOF;
		return 1;
	}
	return kn->kn_data > 0;
}

static int
filt_pipewrite(struct knote *kn, long hint)
{
	struct pipe *pp = kn->kn_fp->f_data;

	if (pp->readers == 0) {
		kn->kn_data = 0;
		kn->kn_flags |= EV_EOF;
		return 1;
	}
	kn->kn_data = PIPE_SIZE - pp->len;
	return kn->kn_data >= PIPE_BUF;
}

static const struct filterops pipe_rfiltops = {
	.f_flags = FILTEROP_ISFD | FILTEROP_MPSAFE,
	.f_detach = filt_pipedetach, .f_event = filt_piperead,
	.f_modify = filt_pipemodify, .f_process = filt_pipeprocess,
};
static const struct filterops pipe_wfiltops = {
	.f_flags = FILTEROP_ISFD | FILTEROP_MPSAFE,
	.f_detach = filt_pipedetach, .f_event = filt_pipewrite,
	.f_modify = filt_pipemodify, .f_process = filt_pipeprocess,
};

static int
pipe_kqfilter(struct file *fp, struct knote *kn)
{
	struct pipe *pp = fp->f_data;

	switch (kn->kn_filter) {
	case EVFILT_READ:
		if (!(fp->f_flag & FREAD))
			return EINVAL;
		kn->kn_fop = &pipe_rfiltops;
		break;
	case EVFILT_WRITE:
		if (!(fp->f_flag & FWRITE))
			return EINVAL;
		kn->kn_fop = &pipe_wfiltops;
		break;
	default:
		return EINVAL;
	}
	klist_insert(&pp->klist, kn);
	return 0;
}

static const struct fileops pipeops = {
	pipe_read, pipe_write, pipe_ioctl, pipe_poll, pipe_stat, pipe_close,
	pipe_kqfilter
};

int
sys_pipe2(struct proc *p, uint64_t *args, register_t *retval)
{
	int *ufds = (int *)args[0], flags = (int)args[1];
	struct pipe *pp;
	struct file *rf, *wf;
	int fds[2], err;

	if (flags & ~(O_CLOEXEC | O_NONBLOCK))
		return EINVAL;
	pp = malloc(sizeof(*pp), M_DEVBUF, M_WAITOK | M_ZERO);
	pp->buf = malloc(PIPE_SIZE, M_DEVBUF, M_WAITOK);
	pp->readers = pp->writers = 1;
	pp->ino = __atomic_fetch_add(&pipe_ino, 1, __ATOMIC_RELAXED);
	rw_init(&pp->lock, "pipe");
	klist_init_rwlock(&pp->klist, &pp->lock);
	sigio_init(&pp->rsigio);
	sigio_init(&pp->wsigio);
	vfs_timestamp(&pp->ctime);
	rf = falloc();
	wf = falloc();
	rf->f_type = wf->f_type = DTYPE_PIPE;
	rf->f_ops = wf->f_ops = &pipeops;
	rf->f_data = wf->f_data = pp;
	rf->f_flag = FREAD | (flags & O_NONBLOCK ? FNONBLOCK : 0);
	wf->f_flag = FWRITE | (flags & O_NONBLOCK ? FNONBLOCK : 0);
	if ((err = fd_install(p, rf, &fds[0], flags)) != 0) {
		frele(rf, p);
		frele(wf, p);
		return err;
	}
	if ((err = fd_install(p, wf, &fds[1], flags)) != 0) {
		fdclose(p, fds[0]);
		frele(wf, p);
		return err;
	}
	if ((err = copyout(fds, ufds, sizeof(fds))) != 0) {
		fdclose(p, fds[0]);
		fdclose(p, fds[1]);
	}
	return err;
}

int
sys_pipe(struct proc *p, uint64_t *args, register_t *retval)
{
	uint64_t a[2] = { args[0], 0 };
	return sys_pipe2(p, a, retval);
}
