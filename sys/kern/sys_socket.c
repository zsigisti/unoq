/*	$OpenBSD: sys_socket.c,v 1.68 2025/02/13 12:39:15 bluhm Exp $	*/
/*	$NetBSD: sys_socket.c,v 1.13 1995/08/12 23:59:09 mycroft Exp $	*/

/*
 * Copyright (c) 1982, 1986, 1990, 1993
 *	The Regents of the University of California.  All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 * 3. Neither the name of the University nor the names of its contributors
 *    may be used to endorse or promote products derived from this software
 *    without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE REGENTS AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.  IN NO EVENT SHALL THE REGENTS OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 *
 *	@(#)sys_socket.c	8.1 (Berkeley) 6/10/93
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/file.h>
#include <sys/proc.h>
#include <sys/mbuf.h>
#include <sys/protosw.h>
#include <sys/socket.h>
#include <sys/socketvar.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/poll.h>
#include <sys/fcntl.h>

#include <net/if.h>

const struct fileops socketops = {
	.fo_read	= soo_read,
	.fo_write	= soo_write,
	.fo_ioctl	= soo_ioctl,
	.fo_poll	= soo_poll,	/* unoq: poll/select use fo_poll */
	.fo_kqfilter	= soo_kqfilter,
	.fo_stat	= soo_stat,
	.fo_close	= soo_close
};

/*
 * unoq: poll(2)/select(2) call fo_poll; current OpenBSD only has the
 * kqueue filters.  Same conditions as filt_soread/filt_sowrite in their
 * __EV_POLL mode.  Waiters are woken through knote() (uipc_compat.c).
 */
int
soo_poll(struct file *fp, int events, struct proc *p)
{
	struct socket *so = (struct socket *)fp->f_data;
	int revents = 0;

	solock_shared(so);
	mtx_enter(&so->so_rcv.sb_mtx);
	if (events & (POLLIN | POLLRDNORM)) {
		if (so->so_options & SO_ACCEPTCONN) {
			if (so->so_qlen > 0 || soreadable(so))
				revents |= events & (POLLIN | POLLRDNORM);
		} else if (soreadable(so))
			revents |= events & (POLLIN | POLLRDNORM);
	}
	if (events & (POLLPRI | POLLRDBAND)) {
		if (so->so_oobmark || (so->so_rcv.sb_state & SS_RCVATMARK))
			revents |= events & (POLLPRI | POLLRDBAND);
	}
	/*
	 * Not readable yet: mark the buffer waited-on so sb_notify() is
	 * true and the protocol calls sorwakeup() (the old SB_SEL; with
	 * kqueue unported the knote list that OpenBSD relies on is empty,
	 * and poll fell back to its 100 ms re-scan nap).
	 */
	if ((events & (POLLIN | POLLRDNORM | POLLPRI | POLLRDBAND)) &&
	    revents == 0) {
		so->so_rcv.sb_flags |= SB_WAIT;
		selrecord(&so->so_rcv.sb_klist.kl_sel);
	}
	mtx_leave(&so->so_rcv.sb_mtx);
	/* POLLHUP and POLLOUT are mutually exclusive */
	if (so->so_state & SS_ISDISCONNECTED)
		revents |= POLLHUP;
	else if ((events & (POLLOUT | POLLWRNORM)) &&
	    !(so->so_options & SO_ACCEPTCONN)) {
		if (sowriteable(so))
			revents |= events & (POLLOUT | POLLWRNORM);
		else {
			/* same for space: sowwakeup() once ACKs free it */
			mtx_enter(&so->so_snd.sb_mtx);
			so->so_snd.sb_flags |= SB_WAIT;
			selrecord(&so->so_snd.sb_klist.kl_sel);
			mtx_leave(&so->so_snd.sb_mtx);
		}
	}
	if (so->so_error && !(so->so_options & SO_ACCEPTCONN))
		revents |= POLLERR & events;
	sounlock_shared(so);
	return (revents);
}

int
soo_read(struct file *fp, struct uio *uio, int fflags)
{
	struct socket *so = (struct socket *)fp->f_data;
	int flags = 0;

	if (fp->f_flag & FNONBLOCK)
		flags |= MSG_DONTWAIT;

	return (soreceive(so, NULL, uio, NULL, NULL, &flags, 0));
}

int
soo_write(struct file *fp, struct uio *uio, int fflags)
{
	struct socket *so = (struct socket *)fp->f_data;
	int flags = 0;

	if (fp->f_flag & FNONBLOCK)
		flags |= MSG_DONTWAIT;

	return (sosend(so, NULL, uio, NULL, NULL, flags));
}

/* fcntl(2) F_SETOWN/F_GETOWN on a socket fd lands on so_sigio */
struct sigio_ref *
soo_sigio(struct file *fp)
{
	return &((struct socket *)fp->f_data)->so_sigio;
}

/* FIOASYNC ioctl and fcntl(2) O_ASYNC both land here: SB_ASYNC makes
 * sowakeup() raise SIGIO through so_sigio. */
void
soo_fasync(struct file *fp, int on)
{
	struct socket *so = (struct socket *)fp->f_data;

	mtx_enter(&so->so_rcv.sb_mtx);
	mtx_enter(&so->so_snd.sb_mtx);
	if (on) {
		so->so_rcv.sb_flags |= SB_ASYNC;
		so->so_snd.sb_flags |= SB_ASYNC;
	} else {
		so->so_rcv.sb_flags &= ~SB_ASYNC;
		so->so_snd.sb_flags &= ~SB_ASYNC;
	}
	mtx_leave(&so->so_snd.sb_mtx);
	mtx_leave(&so->so_rcv.sb_mtx);
}

int
soo_ioctl(struct file *fp, u_long cmd, void *data, struct proc *p)
{
	struct socket *so = (struct socket *)fp->f_data;

	switch (cmd) {

	case FIOASYNC:
		soo_fasync(fp, *(int *)data);
		break;

	case FIONBIO:		/* unoq: sys_ioctl() already set FNONBLOCK */
		break;

	case FIONREAD:
		*(int *)data = so->so_rcv.sb_datacc;
		break;

	case FIOSETOWN:
	case SIOCSPGRP:
	case TIOCSPGRP:
		return sigio_setown(&so->so_sigio, cmd, data);

	case FIOGETOWN:
	case SIOCGPGRP:
	case TIOCGPGRP:
		sigio_getown(&so->so_sigio, cmd, data);
		break;

	case SIOCATMARK:
		*(int *)data = (so->so_rcv.sb_state & SS_RCVATMARK) != 0;
		break;

	default:
		/*
		 * Interface/routing/protocol specific ioctls:
		 * interface and routing ioctls should have a
		 * different entry since a socket's unnecessary
		 */
		if (IOCGROUP(cmd) == 'i')
			return ifioctl(so, cmd, data, p);
		if (IOCGROUP(cmd) == 'r')
			return (EOPNOTSUPP);
		return pru_control(so, cmd, data, NULL);
	}

	return (0);
}

int
soo_stat(struct file *fp, struct stat *ub, struct proc *p)
{
	struct socket *so = fp->f_data;

	memset(ub, 0, sizeof (*ub));
	ub->st_mode = S_IFSOCK;
	solock_shared(so);
	mtx_enter(&so->so_rcv.sb_mtx);
	if ((so->so_rcv.sb_state & SS_CANTRCVMORE) == 0 ||
	    so->so_rcv.sb_cc != 0)
		ub->st_mode |= S_IRUSR | S_IRGRP | S_IROTH;
	mtx_leave(&so->so_rcv.sb_mtx);
	mtx_enter(&so->so_snd.sb_mtx);
	if ((so->so_snd.sb_state & SS_CANTSENDMORE) == 0)
		ub->st_mode |= S_IWUSR | S_IWGRP | S_IWOTH;
	mtx_leave(&so->so_snd.sb_mtx);
	ub->st_uid = so->so_euid;
	ub->st_gid = so->so_egid;
	(void)pru_sense(so, ub);
	sounlock_shared(so);
	return (0);
}

int
soo_close(struct file *fp, struct proc *p)
{
	int flags, error = 0;

	if (fp->f_data) {
		flags = (fp->f_flag & FNONBLOCK) ? MSG_DONTWAIT : 0;
		error = soclose(fp->f_data, flags);
	}
	fp->f_data = NULL;
	return (error);
}
