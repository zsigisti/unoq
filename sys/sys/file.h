#ifndef _SYS_FILE_H_
#define _SYS_FILE_H_
#include <sys/param.h>
#include <sys/fcntl.h>
#include <sys/unistd.h>
#include <sys/queue.h>
#include <sys/mutex.h>
#include <sys/sigio.h>

struct proc;
struct uio;
struct stat;
struct file;
struct knote;
struct ucred;

struct fileops {
	int	(*fo_read)(struct file *, struct uio *, int flags);
	int	(*fo_write)(struct file *, struct uio *, int flags);
	int	(*fo_ioctl)(struct file *, u_long, void *, struct proc *);
	int	(*fo_poll)(struct file *, int events, struct proc *);
	int	(*fo_stat)(struct file *, struct stat *, struct proc *);
	int	(*fo_close)(struct file *, struct proc *);
	/* last, so positional initializers without it stay valid */
	int	(*fo_kqfilter)(struct file *, struct knote *);
};
#define FO_POSITION	0x1	/* use and advance f_offset */

/*
 * Field names and meaning as in OpenBSD, which socket code and
 * sysctl(KERN_FILE) rely on.  f_count is atomic; f_flag changes under
 * f_mtx (file_setflags).
 */
struct file {
	LIST_ENTRY(file)	 f_list;	/* filehead: every open file */
	struct mutex		 f_mtx;
	int			 f_count;
	int			 f_type;
	u_int			 f_flag;	/* FREAD|FWRITE|O_* */
	u_int			 f_iflags;	/* FIF_* */
	int			 f_offbusy;	/* f_mtx: foffset_lock held */
	off_t			 f_offset;	/* see foffset_lock */
	void			*f_data;	/* vnode, pipe or socket */
	const struct fileops	*f_ops;
	struct ucred		*f_cred;	/* opener's, held */
	uint64_t		 f_rxfer, f_wxfer, f_seek;
	uint64_t		 f_rbytes, f_wbytes;
	struct sigio_ref	 f_sigio;	/* SIGIO target (fcntl F_SETOWN) */
};
/*
 * foffset_lock: a read, write, getdents or lseek of a regular file or
 * directory owns the shared offset for its whole length, so threads
 * sharing a descriptor don't read the same bytes or lose a seek.
 */
off_t	foffset_lock(struct file *);
void	foffset_unlock(struct file *, off_t);
int	foffset_locks(struct file *);	/* does this file use it? */

#define FIF_HASLOCK	0x01
#define FIF_LARVAL	0x02	/* in the table but not yet visible */
#define FIF_INSERTED	0x80

/* OpenBSD's values: fstat(1) and netstat(1) read them */
#define DTYPE_VNODE	1	/* file */
#define DTYPE_SOCKET	2	/* communications endpoint */
#define DTYPE_PIPE	3	/* pipe */
#define DTYPE_KQUEUE	4	/* event queue */

#ifndef FREAD
#define FREAD		0x0001
#define FWRITE		0x0002
#endif

LIST_HEAD(filelist, file);
extern struct filelist filehead;	/* all open files */
extern int numfiles, maxfiles;
extern struct mutex filelist_mtx;	/* filehead, numfiles */

struct file	*falloc(void);
void		 fhold(struct file *);
int		 fhold_live(struct file *);
void		 file_setflags(struct file *, u_int clr, u_int set);
int		 frele(struct file *, struct proc *);
void		 file_locks_revoke(struct file *, struct proc *);
int		 posixlock_advlock(struct proc *, struct file *, int,
		    struct flock *);
int		 posixlock_getlk(struct proc *, struct file *,
		    struct flock *);
extern const struct fileops vnops;
extern const struct fileops socketops;

/* OpenBSD names, for imported code */
#define FREF(fp)	fhold(fp)
#define FRELE(fp, p)	frele((fp), (p))
int		 closef(struct file *, struct proc *);	/* drops two refs */
int		 flock_lock(struct file *, int);
void		 flock_forget(struct file *);
#endif
