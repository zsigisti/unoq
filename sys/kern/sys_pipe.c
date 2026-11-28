/* Pipes: a 16 KiB ring per direction-less pipe object, two file ends. */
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
#include <sys/event.h>
#include <machine/cpu.h>

#define PIPE_SIZE	16384

struct pipe {
	char		*buf;
	size_t		 head, len;	/* read position, bytes queued */
	int		 readers, writers;
	ino_t		 ino;
	struct timespec	 ctime;
	struct klist	 klist;		/* kqueue: both ends */
};

static ino_t pipe_ino = 1;

static int
pipe_read(struct file *fp, struct uio *uio, int flags)
{
	struct pipe *pp = fp->f_data;
	int err, got = 0;

	while (pp->len == 0) {
		if (pp->writers == 0)
			return 0;
		if (fp->f_flag & FNONBLOCK)
			return EAGAIN;
		if ((err = tsleep(pp, PCATCH, "piperd", 0)) != 0)
			return err;
	}
	while (uio->uio_resid > 0 && pp->len > 0) {
		size_t n = MIN(pp->len, PIPE_SIZE - pp->head);
		n = MIN(n, uio->uio_resid);
		if ((err = uiomove(pp->buf + pp->head, n, uio)) != 0)
			return err;
		pp->head = (pp->head + n) % PIPE_SIZE;
		pp->len -= n;
		got = 1;
	}
	if (got) {
		wakeup(pp);
		knote(&pp->klist, 0);
	}
	return 0;
}

static int
pipe_write(struct file *fp, struct uio *uio, int flags)
{
	struct pipe *pp = fp->f_data;
	size_t orig = uio->uio_resid;
	int err;

	while (uio->uio_resid > 0) {
		if (pp->readers == 0) {
			ptsignal(curproc, SIGPIPE, STHREAD);
			return EPIPE;
		}
		size_t space = PIPE_SIZE - pp->len;
		/* PIPE_BUF atomicity: small writes wait for room */
		if (space == 0 || (uio->uio_resid <= PIPE_BUF &&
		    space < uio->uio_resid)) {
			if (fp->f_flag & FNONBLOCK)
				return uio->uio_resid == orig ? EAGAIN : 0;
			wakeup(pp);
			if ((err = tsleep(pp, PCATCH, "pipewr", 0)) != 0)
				return uio->uio_resid == orig ? err : 0;
			continue;
		}
		size_t tail = (pp->head + pp->len) % PIPE_SIZE;
		size_t n = MIN(space, PIPE_SIZE - tail);
		n = MIN(n, uio->uio_resid);
		if ((err = uiomove(pp->buf + tail, n, uio)) != 0)
			return err;
		pp->len += n;
		wakeup(pp);
		knote(&pp->klist, 0);
	}
	return 0;
}

static int
pipe_ioctl(struct file *fp, u_long cmd, void *data, struct proc *p)
{
	struct pipe *pp = fp->f_data;

	switch (cmd) {
	case FIONREAD:
		*(int *)data = (int)pp->len;
		return 0;
	case FIONBIO:
	case FIOASYNC:
		return 0;
	}
	return ENOTTY;
}

static int
pipe_poll(struct file *fp, int events, struct proc *p)
{
	struct pipe *pp = fp->f_data;
	int rev = 0;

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

	if (fp->f_flag & FREAD)
		pp->readers--;
	if (fp->f_flag & FWRITE)
		pp->writers--;
	wakeup(pp);
	knote(&pp->klist, 0);		/* the other end sees EOF */
	if (pp->readers == 0 && pp->writers == 0) {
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

	klist_remove(&pp->klist, kn);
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
	.f_flags = FILTEROP_ISFD, .f_detach = filt_pipedetach,
	.f_event = filt_piperead,
};
static const struct filterops pipe_wfiltops = {
	.f_flags = FILTEROP_ISFD, .f_detach = filt_pipedetach,
	.f_event = filt_pipewrite,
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
	pp->ino = pipe_ino++;
	klist_init(&pp->klist, NULL, NULL);	/* giant-locked */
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
