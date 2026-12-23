#ifndef _SYS_TTY_H_
#define _SYS_TTY_H_
#include <sys/srwlock.h>
#include <sys/param.h>
#include <sys/termios.h>
#include <sys/ttycom.h>
#include <sys/lock.h>
#include <sys/queue.h>
#include <sys/sigio.h>

struct pgrp;
struct session;
struct proc;
struct uio;

#define TTYQ_SIZE	4096

struct ttyq {
	char		buf[TTYQ_SIZE];
	unsigned	head, tail;	/* head: next read, tail: next write */
};

/*
 * t_lock (a sleeping lock one thread may take again) covers a tty's
 * queues except t_rawq (t_rawlock: interrupts fill it), its termios,
 * state and line, and is held across a read's or write's copy to user
 * memory.  t_pgrp/t_session are under proctree_mtx.
 */
struct tty {
	struct srwlock	 t_lock;
	struct termios	 t_termios;
	dev_t		 t_dev;		/* for ps(1) and KERN_PROC_TTY */
	struct winsize	 t_winsize;
	struct pgrp	*t_pgrp;
	struct session	*t_session;
	struct ttyq	 t_rawq;	/* filled from interrupts */
	struct spinlock	 t_rawlock;
	struct ttyq	 t_canq;	/* ready for read() */
	struct ttyq	 t_outq;	/* output, if t_start is set (ptys) */
	char		 t_line[1024];	/* line being edited (ICANON) */
	int		 t_linelen;
	int		 t_lnext;	/* next char literal */
	int		 t_state;
	int		 t_openers;
	void		 (*t_oproc)(struct tty *, int c);	/* output one char */
	/*
	 * Queued output (ptys): t_oproc appends to t_outq, ttwrite()
	 * waits for room there, and t_start is called once a batch of
	 * output has been queued.  t_notify reports TIOCPKT_* events
	 * (flush, stop, start) to the master.
	 */
	void		 (*t_start)(struct tty *);
	void		 (*t_notify)(struct tty *, int pkt);
	int		 (*t_param)(struct tty *, struct termios *);	/* hw: speed etc. */
	void		*t_sc;		/* driver data */
	const char	*t_name;
	int		 t_async;	/* FIOASYNC/O_ASYNC: SIGIO on input */
	struct sigio_ref	 t_sigio;	/* F_SETOWN/FIOSETOWN target */
	void		*t_sel;		/* who polls it, or its pty master */
};
#define TS_ISOPEN	0x01
#define TS_STOPPED	0x02	/* ^S */
#define TS_EOF		0x04	/* ^D on an empty line */
#define TS_ZOMBIE	0x08	/* hung up: reads EOF, writes EIO */

#define t_iflag	t_termios.c_iflag
#define t_oflag	t_termios.c_oflag
#define t_cflag	t_termios.c_cflag
#define t_lflag	t_termios.c_lflag
#define t_cc	t_termios.c_cc

void	ttywakeup(struct tty *, const volatile void *);
void	tty_init(struct tty *, const char *name, void (*oproc)(struct tty *, int));
void	tty_setup(struct tty *, const char *name, void (*oproc)(struct tty *, int));
void	ttyinput(struct tty *, int c);		/* process context */
int	tty_canroom(struct tty *);
void	ttyflush(struct tty *, int rw);		/* FREAD and/or FWRITE */
void	ttyhangup(struct tty *);
void	tty_pgsignal(struct tty *, int);
void	ttyrevoke(dev_t, struct proc *);
int	ttyq_len(struct ttyq *);
int	ttyq_put(struct ttyq *, int c);
int	ttyq_get(struct ttyq *);
void	ttyq_flush(struct ttyq *);
int	tty_rint(struct tty *, int c);		/* interrupt context; -1 = full */
void	tty_process_input(struct tty *);	/* process context */
int	ttyopen(struct tty *, struct proc *, int flags);
int	ttyclose(struct tty *, struct proc *);
int	ttread(struct tty *, struct uio *, int flag);
int	ttwrite(struct tty *, struct uio *, int flag);
int	ttioctl(struct tty *, u_long, void *, int flag, struct proc *);
int	ttpoll(struct tty *, int events, struct proc *);
void	tty_kthread_start(void);
extern struct tty *constty;

/* /dev/ptm: openpty(3) */
struct ptmget {
	int	cfd;
	int	sfd;
	char	cn[16];
	char	sn[16];
};
#define PTMGET		_IOR('t', 1, struct ptmget)
#define TTY_GID		4	/* group "tty" */
void	ptyinit(void);
#endif
