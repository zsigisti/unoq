/* read/write/ioctl/fcntl/dup/poll/select. */
#include <sys/systm.h>
#include <sys/malloc.h>
#include <sys/proc.h>
#include <sys/pledge.h>
#include <sys/uio.h>
#include <sys/ktrace.h>
#include <sys/file.h>
#include <sys/filedesc.h>
#include <sys/vnode.h>
#include <sys/uio.h>
#include <sys/ioccom.h>
#include <sys/filio.h>
#include <sys/fcntl.h>
#include <sys/poll.h>
#include <sys/select.h>
#include <sys/time.h>
#include <sys/termios.h>
#include <sys/limits.h>
#include <sys/syslimits.h>
#include <sys/signal.h>
#include <sys/tty.h>
#include <machine/cpu.h>

#define SYSARGS	struct proc *p, uint64_t *args, register_t *retval

extern int selchan;

/* async-I/O plumbing owned by the object layer (kern_sigio.c does the rest) */
struct sigio_ref *pipe_sigio(struct file *);
void		 pipe_setasync(struct file *, int);
struct sigio_ref *fifo_sigio(struct vnode *, int fflag);
void		 fifo_setasync(struct vnode *, int fflag, int on);
struct tty	*spec_tty(struct vnode *);
struct sigio_ref *soo_sigio(struct file *);
void		 soo_fasync(struct file *, int on);

/*
 * Where F_SETOWN/FIOSETOWN registrations and FIOASYNC/O_ASYNC flags
 * live for this descriptor: the socket, the pipe direction or fifo
 * direction, the tty behind a character device, or — for everything
 * else — the file itself (stored, but no object ever raises SIGIO).
 */
static struct sigio_ref *
sigio_target(struct file *fp)
{
	struct vnode *vp;
	struct tty *tp;
	struct sigio_ref *sir;

	switch (fp->f_type) {
	case DTYPE_SOCKET:
		return soo_sigio(fp);
	case DTYPE_PIPE:
		return pipe_sigio(fp);
	case DTYPE_VNODE:
		vp = fp->f_data;
		if (vp->v_type == VFIFO &&
		    (sir = fifo_sigio(vp, fp->f_flag)) != NULL)
			return sir;
		if (vp->v_type == VCHR && (tp = spec_tty(vp)) != NULL)
			return &tp->t_sigio;
		break;
	}
	return &fp->f_sigio;
}

static void
file_setasync(struct file *fp, int on)
{
	struct vnode *vp;
	struct tty *tp;

	switch (fp->f_type) {
	case DTYPE_SOCKET:
		soo_fasync(fp, on);
		break;
	case DTYPE_PIPE:
		pipe_setasync(fp, on);
		break;
	case DTYPE_VNODE:
		vp = fp->f_data;
		if (vp->v_type == VFIFO)
			fifo_setasync(vp, fp->f_flag, on);
		else if (vp->v_type == VCHR && (tp = spec_tty(vp)) != NULL)
			tp->t_async = on;
		break;
	}
}

static int
dofileio(struct proc *p, int fd, struct iovec *iov, int iovcnt, off_t *offp,
    int rw, register_t *retval)
{
	struct file *fp = fd_getfile(p->p_fd, fd);
	struct uio uio;
	size_t total = 0;
	int err;

	if (fp == NULL)
		return EBADF;
	if (!(fp->f_flag & (rw == UIO_READ ? FREAD : FWRITE))) {
		FRELE(fp, p);
		return EBADF;
	}
	for (int i = 0; i < iovcnt; i++) {
		if (iov[i].iov_len > SSIZE_MAX - total) {
			FRELE(fp, p);
			return EINVAL;
		}
		total += iov[i].iov_len;
	}
	uio.uio_iov = iov;
	uio.uio_iovcnt = iovcnt;
	uio.uio_resid = total;
	uio.uio_segflg = UIO_USERSPACE;
	uio.uio_rw = rw;
	uio.uio_procp = p;
	int offlk = 0;
	if (offp) {
		if (fp->f_type != DTYPE_VNODE ||
		    ((struct vnode *)fp->f_data)->v_type == VFIFO) {
			FRELE(fp, p);
			return ESPIPE;
		}
		uio.uio_offset = *offp;
	} else if (foffset_locks(fp)) {
		uio.uio_offset = foffset_lock(fp);
		offlk = 1;
	} else
		uio.uio_offset = fp->f_offset;

	/* ktrace: the transfer moves iov along, so keep a copy for genio */
	struct iovec *ktriov = NULL;
	if (KTRPOINT(p, KTR_GENIO) && iovcnt > 0) {
		ktriov = mallocarray(iovcnt, sizeof(*iov), M_TEMP, M_WAITOK);
		memcpy(ktriov, iov, iovcnt * sizeof(*iov));
	}
	err = rw == UIO_READ ? fp->f_ops->fo_read(fp, &uio, 0) :
	    fp->f_ops->fo_write(fp, &uio, 0);
	if (err && uio.uio_resid != total &&
	    (err == ERESTART || err == EINTR || err == EWOULDBLOCK))
		err = 0;	/* partial transfer */
	if (offlk)
		foffset_unlock(fp, uio.uio_offset);
	else if (!offp && fp->f_type == DTYPE_VNODE)
		fp->f_offset = uio.uio_offset;
	retval[0] = total - uio.uio_resid;
	if (ktriov != NULL) {
		if (err == 0 && retval[0] > 0)
			ktrgenio(p, fd, rw, ktriov, retval[0]);
		free(ktriov, M_TEMP, iovcnt * sizeof(*iov));
	}
	frele(fp, p);
	return err;
}

int
sys_read(SYSARGS)
{
	struct iovec iov = { (void *)args[1], (size_t)args[2] };
	return dofileio(p, (int)args[0], &iov, 1, NULL, UIO_READ, retval);
}

int
sys_write(SYSARGS)
{
	struct iovec iov = { (void *)args[1], (size_t)args[2] };
	return dofileio(p, (int)args[0], &iov, 1, NULL, UIO_WRITE, retval);
}

int
sys_pread(SYSARGS)
{
	struct iovec iov = { (void *)args[1], (size_t)args[2] };
	off_t off = (off_t)args[3];
	return dofileio(p, (int)args[0], &iov, 1, &off, UIO_READ, retval);
}

int
sys_pwrite(SYSARGS)
{
	struct iovec iov = { (void *)args[1], (size_t)args[2] };
	off_t off = (off_t)args[3];
	return dofileio(p, (int)args[0], &iov, 1, &off, UIO_WRITE, retval);
}

static int
iovio(struct proc *p, uint64_t *args, off_t *offp, int rw, register_t *retval)
{
	int cnt = (int)args[2], err;
	struct iovec small[UIO_SMALLIOV], *iov = small;

	if (cnt <= 0 || cnt > IOV_MAX)
		return EINVAL;
	if (cnt > UIO_SMALLIOV)
		iov = mallocarray(cnt, sizeof(*iov), M_TEMP, M_WAITOK);
	err = copyin((void *)args[1], iov, cnt * sizeof(*iov));
	if (err == 0)
		err = dofileio(p, (int)args[0], iov, cnt, offp, rw, retval);
	if (iov != small)
		free(iov, M_TEMP, 0);
	return err;
}

int
sys_readv(SYSARGS)
{
	return iovio(p, args, NULL, UIO_READ, retval);
}

int
sys_writev(SYSARGS)
{
	return iovio(p, args, NULL, UIO_WRITE, retval);
}

int
sys_preadv(SYSARGS)
{
	off_t off = (off_t)args[3];
	return iovio(p, args, &off, UIO_READ, retval);
}

int
sys_pwritev(SYSARGS)
{
	off_t off = (off_t)args[3];
	return iovio(p, args, &off, UIO_WRITE, retval);
}

int
sys_ioctl(SYSARGS)
{
	struct file *fp = fd_getfile(p->p_fd, (int)args[0]);
	u_long cmd = (u_long)args[1];
	void *udata = (void *)args[2];
	size_t size = IOCPARM_LEN(cmd);
	char stkbuf[128], *data = stkbuf;
	int err = 0;

	if (fp == NULL)
		return EBADF;
	if (size > IOCPARM_MAX) {
		FRELE(fp, p);
		return ENOTTY;
	}
	if ((err = pledge_ioctl(p, (long)cmd, fp)) != 0) {
		FRELE(fp, p);
		return err;
	}
	if (size > sizeof(stkbuf))
		data = malloc(size, M_TEMP, M_WAITOK);
	memset(data, 0, MIN(size, sizeof(stkbuf)));
	if (cmd & IOC_IN) {
		if (size)
			err = copyin(udata, data, size);
		else
			*(void **)data = udata;
	} else if ((cmd & IOC_OUT) && size)
		memset(data, 0, size);
	else if (cmd & IOC_VOID)
		*(void **)data = udata;
	if (err)
		goto out;

	switch (cmd) {
	case FIOCLEX:
		err = fd_setflags(p->p_fd, (int)args[0], 0, UF_EXCLOSE);
		break;
	case FIONCLEX:
		err = fd_setflags(p->p_fd, (int)args[0], UF_EXCLOSE, 0);
		break;
	case FIONBIO:
		if (*(int *)data)
			file_setflags(fp, 0, FNONBLOCK);
		else
			file_setflags(fp, FNONBLOCK, 0);
		err = fp->f_ops->fo_ioctl(fp, cmd, data, p);
		if (err == ENOTTY)
			err = 0;
		break;
	default:
		err = fp->f_ops->fo_ioctl(fp, cmd, data, p);
	}
	if (err == 0 && (cmd & IOC_OUT) && size)
		err = copyout(data, udata, size);
out:
	if (data != stkbuf)
		free(data, M_TEMP, size);
	FRELE(fp, p);
	return err;
}

static int fcntl_file(struct proc *, struct file *, int, int, long,
    register_t *);

int
sys_fcntl(SYSARGS)
{
	int fd = (int)args[0], err;
	struct file *fp = fd_getfile(p->p_fd, fd);

	if (fp == NULL)
		return EBADF;
	err = fcntl_file(p, fp, fd, (int)args[1], (long)args[2], retval);
	FRELE(fp, p);
	return err;
}

/* the file is held */
static int
fcntl_file(struct proc *p, struct file *fp, int fd, int cmd, long arg,
    register_t *retval)
{
	struct filedesc *fdp = p->p_fd;
	int nfd, err;

	if ((err = pledge_fcntl(p, cmd)) != 0)
		return err;
	switch (cmd) {
	case F_DUPFD:
	case F_DUPFD_CLOEXEC:
		if (arg < 0)
			return EINVAL;
		err = fd_dup(p, fd, (int)arg, cmd == F_DUPFD_CLOEXEC ?
		    O_CLOEXEC : 0, 0, &nfd);
		if (err == 0)
			retval[0] = nfd;
		return err;
	case F_GETFD: {
		int fl = fd_getflags(fdp, fd);
		if (fl < 0)
			return EBADF;
		retval[0] = (fl & UF_EXCLOSE) ? FD_CLOEXEC : 0;
		return 0;
	}
	case F_SETFD:
		if (arg & FD_CLOEXEC)
			return fd_setflags(fdp, fd, 0, UF_EXCLOSE);
		return fd_setflags(fdp, fd, UF_EXCLOSE, 0);
	case F_GETFL:
		retval[0] = OFLAGS(fp->f_flag);
		return 0;
	case F_SETFL: {
		u_int old = fp->f_flag & FASYNC;
		u_int new;

		file_setflags(fp, FNONBLOCK | FAPPEND | FASYNC,
		    FFLAGS(arg) & (FNONBLOCK | FAPPEND | FASYNC));
		new = fp->f_flag & FASYNC;
		if (new != old)
			file_setasync(fp, new != 0);
		return 0;
	}
	case F_GETOWN: {
		int own = 0;
		sigio_getown(sigio_target(fp), cmd, (caddr_t)&own);
		retval[0] = own;
		return 0;
	}
	case F_SETOWN: {
		int pid = (int)arg;
		return sigio_setown(sigio_target(fp), cmd, (caddr_t)&pid);
	}
	case F_GETLK:
	case F_SETLK:
	case F_SETLKW: {
		struct flock fl;
		int err;

		if (fp->f_type != DTYPE_VNODE)
			return ENOTSUP;
		if ((err = pledge_flock(p)) != 0)
			return err;
		if ((err = copyin((void *)arg, &fl, sizeof(fl))) != 0)
			return err;
		if (cmd == F_GETLK) {
			err = posixlock_getlk(p, fp, &fl);
			if (err)
				return err;
			return copyout(&fl, (void *)arg, sizeof(fl));
		}
		return posixlock_advlock(p, fp, cmd, &fl);
	}
	case F_ISATTY:
		if (fp->f_type == DTYPE_VNODE &&
		    ((struct vnode *)fp->f_data)->v_type == VCHR) {
			struct termios t;
			if (fp->f_ops->fo_ioctl(fp, TIOCGETA, &t, p) == 0) {
				retval[0] = 1;
				return 0;
			}
		}
		return ENOTTY;		/* libc: isatty() = (fcntl != -1) */
	}
	return EINVAL;
}

int
sys_flock(SYSARGS)
{
	struct file *fp;
	int err;

	if ((err = pledge_flock(p)) != 0)
		return err;
	if ((fp = fd_getfile_ref(p->p_fd, (int)args[0])) == NULL)
		return EBADF;
	/* the reference keeps fp alive while a blocking flock sleeps */
	err = flock_lock(fp, (int)args[1]);
	FRELE(fp, p);
	return err;
}

int
sys_dup(SYSARGS)
{
	int nfd, err = fd_dup(p, (int)args[0], 0, 0, 0, &nfd);
	if (err == 0)
		retval[0] = nfd;
	return err;
}

int
sys_dup2(SYSARGS)
{
	int nfd, err = fd_dup(p, (int)args[0], (int)args[1], 0, 1, &nfd);
	if (err == 0)
		retval[0] = nfd;
	return err;
}

int
sys_dup3(SYSARGS)
{
	int flags = (int)args[2], nfd, err;

	if (flags & ~O_CLOEXEC)
		return EINVAL;
	if ((int)args[0] == (int)args[1])
		return EINVAL;
	err = fd_dup(p, (int)args[0], (int)args[1], flags, 1, &nfd);
	if (err == 0)
		retval[0] = nfd;
	return err;
}

int
sys_getdtablecount(SYSARGS)
{
	retval[0] = fd_count(p->p_fd);
	return 0;
}

/* ---- poll / select ---- */

static int
pollscan(struct proc *p, struct pollfd *pfd, int n)
{
	int ready = 0;

	for (int i = 0; i < n; i++) {
		struct file *fp;
		pfd[i].revents = 0;
		if (pfd[i].fd < 0)
			continue;
		fp = fd_getfile(p->p_fd, pfd[i].fd);
		if (fp == NULL) {
			pfd[i].revents = POLLNVAL;
			ready++;
			continue;
		}
		pfd[i].revents = fp->f_ops->fo_poll ?
		    (short)fp->f_ops->fo_poll(fp,
		    pfd[i].events | POLLHUP | POLLERR, p) : 0;
		pfd[i].revents &= pfd[i].events | POLLHUP | POLLERR | POLLNVAL;
		FRELE(fp, p);
		if (pfd[i].revents)
			ready++;
	}
	return ready;
}

/*
 * Remember the wakeup generation before a scan: softnet and other threads
 * on other CPUs may wake selchan between the scan and
 * the sleep, and the sleep must not then wait for the next one (that
 * cost a whole nap).  sleep_interlocked compares under sched_lock.
 */
static void
selsnap(struct proc *p)
{
	extern volatile u_int selgen;

	p->p_selseen = __atomic_load_n(&selgen, __ATOMIC_ACQUIRE);
	p->p_selcheck = 1;
}

/* Sleep until something happens or the deadline (ns uptime, 0 = never). */
static int
pollsleep(uint64_t deadline)
{
	int timo = 0;

	if (deadline) {
		uint64_t now = nsecuptime();
		if (now >= deadline)
			return EWOULDBLOCK;
		timo = (int)MAX(1, (deadline - now) * hz / 1000000000ULL);
	}
	/*
	 * Whatever isn't ready wakes us (selrecord).  The look every 5 s is
	 * a net under that; polltest finds what falls into it.
	 */
	if (timo == 0 || timo > 5 * hz)
		timo = 5 * hz;
	int err = deadline && timo < 5 * hz ?
	    tsleep_until(&selchan, PCATCH, "poll", deadline) :
	    tsleep(&selchan, PCATCH, "poll", timo);
	curproc->p_selcheck = 0;
	return err == EWOULDBLOCK ? 0 : err;
}

int
dopoll(struct proc *p, struct pollfd *upfd, u_int nfds, uint64_t deadline,
    int nowait, const sigset_t *umask, register_t *retval)
{
	struct pollfd small[16], *pfd = small;
	sigset_t omask = p->p_sigmask;
	int err, ready;

	if (nfds > 1024)
		return EINVAL;
	if (nfds > nitems(small))
		pfd = mallocarray(nfds, sizeof(*pfd), M_TEMP, M_WAITOK);
	if ((err = copyin(upfd, pfd, nfds * sizeof(*pfd))) != 0)
		goto out;
	if (umask)
		p->p_sigmask = *umask & ~(sigmask(SIGKILL) | sigmask(SIGSTOP));
	for (;;) {
		selsnap(p);
		ready = pollscan(p, pfd, nfds);
		if (ready || nowait)
			break;
		if ((err = pollsleep(deadline)) != 0)
			break;
		if (deadline && nsecuptime() >= deadline)
			break;
	}
	if (err == EWOULDBLOCK)
		err = 0;
	if (err == ERESTART)
		err = EINTR;
	if (umask) {
		if (err == EINTR) {
			p->p_oldmask = omask;
			PFLAG_SET(p, P_SIGSUSPEND);
		} else
			p->p_sigmask = omask;
	}
	if (err == 0) {
		err = copyout(pfd, upfd, nfds * sizeof(*pfd));
		retval[0] = ready;
	}
out:
	if (pfd != small)
		free(pfd, M_TEMP, 0);
	return err;
}

int
sys_poll(SYSARGS)
{
	int timeout = (int)args[2];
	uint64_t deadline = 0;

	if (timeout > 0)
		deadline = nsecuptime() + (uint64_t)timeout * 1000000ULL;
	return dopoll(p, (void *)args[0], (u_int)args[1], deadline,
	    timeout == 0, NULL, retval);
}

int
sys_ppoll(SYSARGS)
{
	struct timespec ts;
	sigset_t mask;
	uint64_t deadline = 0;
	int nowait = 0, err;

	if (args[2]) {
		if ((err = copyin((void *)args[2], &ts, sizeof(ts))) != 0)
			return err;
		if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000)
			return EINVAL;
		if (ts.tv_sec == 0 && ts.tv_nsec == 0)
			nowait = 1;
		else
			deadline = nsecuptime() + ts.tv_sec * 1000000000ULL +
			    ts.tv_nsec;
	}
	if (args[3] && (err = copyin((void *)args[3], &mask, sizeof(mask))))
		return err;
	return dopoll(p, (void *)args[0], (u_int)args[1], deadline, nowait,
	    args[3] ? &mask : NULL, retval);
}

static int
doselect(struct proc *p, int nd, fd_set *uin, fd_set *uou, fd_set *uex,
    uint64_t deadline, int nowait, const sigset_t *umask, register_t *retval)
{
	fd_set in, ou, ex, rin, rou, rex;
	sigset_t omask = p->p_sigmask;
	int err = 0, n;

	if (nd < 0)
		return EINVAL;
	if (nd > FD_SETSIZE)
		nd = FD_SETSIZE;
	size_t bytes = howmany(nd, NFDBITS) * sizeof(fd_mask);
	FD_ZERO(&in);
	FD_ZERO(&ou);
	FD_ZERO(&ex);
	if ((uin && (err = copyin(uin, &in, bytes))) ||
	    (uou && (err = copyin(uou, &ou, bytes))) ||
	    (uex && (err = copyin(uex, &ex, bytes))))
		return err;
	if (umask)
		p->p_sigmask = *umask & ~(sigmask(SIGKILL) | sigmask(SIGSTOP));
	for (;;) {
		selsnap(p);
		n = 0;
		FD_ZERO(&rin);
		FD_ZERO(&rou);
		FD_ZERO(&rex);
		for (int fd = 0; fd < nd; fd++) {
			int ev = 0;
			if (FD_ISSET(fd, &in))
				ev |= POLLIN | POLLRDNORM;
			if (FD_ISSET(fd, &ou))
				ev |= POLLOUT | POLLWRNORM;
			if (FD_ISSET(fd, &ex))
				ev |= POLLPRI;
			if (!ev)
				continue;
			struct file *fp = fd_getfile(p->p_fd, fd);
			if (fp == NULL) {
				err = EBADF;
				goto done;
			}
			int r = fp->f_ops->fo_poll ?
			    fp->f_ops->fo_poll(fp, ev, p) : 0;
			FRELE(fp, p);
			if ((r & (POLLIN | POLLRDNORM | POLLHUP)) &&
			    FD_ISSET(fd, &in)) {
				FD_SET(fd, &rin);
				n++;
			}
			if ((r & (POLLOUT | POLLWRNORM | POLLERR)) &&
			    FD_ISSET(fd, &ou)) {
				FD_SET(fd, &rou);
				n++;
			}
			if ((r & POLLPRI) && FD_ISSET(fd, &ex)) {
				FD_SET(fd, &rex);
				n++;
			}
		}
		if (n || nowait)
			break;
		if ((err = pollsleep(deadline)) != 0)
			break;
		if (deadline && nsecuptime() >= deadline)
			break;
	}
done:
	if (err == EWOULDBLOCK)
		err = 0;
	if (err == ERESTART)
		err = EINTR;
	if (umask) {
		if (err == EINTR) {
			p->p_oldmask = omask;
			PFLAG_SET(p, P_SIGSUSPEND);
		} else
			p->p_sigmask = omask;
	}
	if (err)
		return err;
	if ((uin && (err = copyout(&rin, uin, bytes))) ||
	    (uou && (err = copyout(&rou, uou, bytes))) ||
	    (uex && (err = copyout(&rex, uex, bytes))))
		return err;
	retval[0] = n;
	return 0;
}

int
sys_select(SYSARGS)
{
	struct timeval tv;
	uint64_t deadline = 0;
	int nowait = 0, err;

	if (args[4]) {
		if ((err = copyin((void *)args[4], &tv, sizeof(tv))) != 0)
			return err;
		if (tv.tv_sec < 0 || tv.tv_usec < 0 || tv.tv_usec >= 1000000)
			return EINVAL;
		if (tv.tv_sec == 0 && tv.tv_usec == 0)
			nowait = 1;
		else
			deadline = nsecuptime() + tv.tv_sec * 1000000000ULL +
			    tv.tv_usec * 1000ULL;
	}
	return doselect(p, (int)args[0], (void *)args[1], (void *)args[2],
	    (void *)args[3], deadline, nowait, NULL, retval);
}

int
sys_pselect(SYSARGS)
{
	struct timespec ts;
	sigset_t mask;
	uint64_t deadline = 0;
	int nowait = 0, err;

	if (args[4]) {
		if ((err = copyin((void *)args[4], &ts, sizeof(ts))) != 0)
			return err;
		if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000)
			return EINVAL;
		if (ts.tv_sec == 0 && ts.tv_nsec == 0)
			nowait = 1;
		else
			deadline = nsecuptime() + ts.tv_sec * 1000000000ULL +
			    ts.tv_nsec;
	}
	if (args[5] && (err = copyin((void *)args[5], &mask, sizeof(mask))))
		return err;
	return doselect(p, (int)args[0], (void *)args[1], (void *)args[2],
	    (void *)args[3], deadline, nowait, args[5] ? &mask : NULL, retval);
}
