#ifndef _SYS_FILEDESC_H_
#define _SYS_FILEDESC_H_
#include <sys/param.h>
#include <sys/mutex.h>
#include <sys/rwlock.h>

#define NDFILE		64
#define UF_EXCLOSE	0x01
#define UF_PLEDGED	0x02
#define UF_FORKCLOSE	0x04
#define UF_PLEDGEOPEN	0x08

struct file;
struct proc;

/* locking: see kern_descrip.c */
struct filedesc {
	struct rwlock	 fd_lock;		/* fdplock: table changes */
	struct mutex	 fd_fplock;		/* the slot arrays, lookups */
	u_int		 fd_refs;
	int		 fd_nfiles;		/* slots allocated */
	struct file	**fd_ofiles;
	char		*fd_ofileflags;
	int		 fd_lastfile;
	LIST_HEAD(, kqueue)	 fd_kqlist;	/* kqueues of this table */
	u_int		 fd_nuserevents;	/* EVFILT_USER knotes */
};

struct filedesc	*fdinit(void);
struct filedesc	*fdcopy(struct filedesc *);
void		 fdfree(struct filedesc *, struct proc *);
void		 fdhold(struct filedesc *);
void		 fdrele(struct filedesc *);
void		 fdcloseexec(struct proc *);
int		 fdalloc(struct proc *, int want, int *result);
struct file	*fd_getfile(struct filedesc *, int fd);	/* held: FRELE */
int		 fd_getflags(struct filedesc *, int fd);
int		 fd_setflags(struct filedesc *, int fd, int clr, int set);
int		 fd_count(struct filedesc *);
struct file	*fd_slot(struct filedesc *, int fd);
void		 fd_setslot(struct filedesc *, int fd, struct file *, int flags);
void		 fdcloseabove(struct proc *, int fd);
int		 fd_install(struct proc *, struct file *, int *fdp, int flags);
int		 fdclose(struct proc *, int fd);
int		 fd_dupopen(struct proc *, int fd, int old, int fflags, int flags);
int		 fd_dup(struct proc *, int old, int new, int flags, int dup2,
		    int *result);

/*
 * OpenBSD's two-step descriptor allocation, for socket code: fd_falloc()
 * reserves the slot with a larval file that fd_getfile() does not see,
 * fdinsert() publishes it, fdremove() gives the slot back.  All three,
 * and fdalloc(), run under fdplock.
 */
int		 fd_falloc(struct proc *, struct file **, int *fdp);
void		 fdinsert(struct filedesc *, int fd, int flags, struct file *);
void		 fdremove(struct filedesc *, int fd);
#define fd_getfile_ref(fdp, fd)	fd_getfile((fdp), (fd))
int		 fd_checkclosed(struct filedesc *, int fd, struct file *);
#define fdplock(fdp)		rw_enter_write(&(fdp)->fd_lock)
#define fdpunlock(fdp)		rw_exit_write(&(fdp)->fd_lock)
#define fdpassertlocked(fdp)	rw_assert_wrlock(&(fdp)->fd_lock)
#endif
