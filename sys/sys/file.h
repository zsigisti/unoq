#ifndef _SYS_FILE_H_
#define _SYS_FILE_H_
#include <sys/param.h>
#include <sys/fcntl.h>
#include <sys/unistd.h>

struct proc;
struct uio;
struct stat;
struct file;

struct fileops {
	int	(*fo_read)(struct file *, struct uio *, int flags);
	int	(*fo_write)(struct file *, struct uio *, int flags);
	int	(*fo_ioctl)(struct file *, u_long, void *, struct proc *);
	int	(*fo_poll)(struct file *, int events, struct proc *);
	int	(*fo_stat)(struct file *, struct stat *, struct proc *);
	int	(*fo_close)(struct file *, struct proc *);
};
#define FO_POSITION	0x1	/* use and advance f_offset */

struct file {
	int			 f_count;
	int			 f_type;
	u_int			 f_flag;	/* FREAD|FWRITE|O_* */
	off_t			 f_offset;
	void			*f_data;	/* vnode or pipe */
	const struct fileops	*f_ops;
};
/* OpenBSD's values: fstat(1) and netstat(1) read them */
#define DTYPE_VNODE	1	/* file */
#define DTYPE_SOCKET	2	/* communications endpoint */
#define DTYPE_PIPE	3	/* pipe */
#define DTYPE_KQUEUE	4	/* event queue */

#ifndef FREAD
#define FREAD		0x0001
#define FWRITE		0x0002
#endif

struct file	*falloc(void);
void		 fhold(struct file *);
int		 frele(struct file *, struct proc *);
extern const struct fileops vnops;
#endif
