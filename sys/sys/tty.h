#ifndef _SYS_TTY_H_
#define _SYS_TTY_H_
#include <sys/param.h>
#include <sys/termios.h>
#include <sys/ttycom.h>
#include <sys/lock.h>

struct pgrp;
struct session;
struct proc;
struct uio;

#define TTYQ_SIZE	4096

struct ttyq {
	char		buf[TTYQ_SIZE];
	unsigned	head, tail;	/* head: next read, tail: next write */
};

struct tty {
	struct termios	 t_termios;
	struct winsize	 t_winsize;
	struct pgrp	*t_pgrp;
	struct session	*t_session;
	struct ttyq	 t_rawq;	/* filled from interrupts */
	struct spinlock	 t_rawlock;
	struct ttyq	 t_canq;	/* ready for read() */
	char		 t_line[1024];	/* line being edited (ICANON) */
	int		 t_linelen;
	int		 t_lnext;	/* next char literal */
	int		 t_state;
	int		 t_openers;
	void		 (*t_oproc)(struct tty *, int c);	/* output one char */
	const char	*t_name;
};
#define TS_ISOPEN	0x01
#define TS_STOPPED	0x02	/* ^S */
#define TS_EOF		0x04	/* ^D on an empty line */

#define t_iflag	t_termios.c_iflag
#define t_oflag	t_termios.c_oflag
#define t_cflag	t_termios.c_cflag
#define t_lflag	t_termios.c_lflag
#define t_cc	t_termios.c_cc

void	tty_init(struct tty *, const char *name, void (*oproc)(struct tty *, int));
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
#endif
