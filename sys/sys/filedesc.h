#ifndef _SYS_FILEDESC_H_
#define _SYS_FILEDESC_H_
#include <sys/param.h>

#define NDFILE		64
#define UF_EXCLOSE	0x01
#define UF_PLEDGED	0x02
#define UF_FORKCLOSE	0x04
#define UF_PLEDGEOPEN	0x08

struct file;
struct proc;

struct filedesc {
	int		 fd_refs;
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
void		 fdcloseexec(struct proc *);
int		 fdalloc(struct proc *, int want, int *result);
struct file	*fd_getfile(struct filedesc *, int fd);
int		 fd_install(struct proc *, struct file *, int *fdp, int flags);
int		 fdclose(struct proc *, int fd);
int		 fd_dup(struct proc *, int old, int new, int flags, int dup2,
		    int *result);

/*
 * OpenBSD's two-step descriptor allocation, for socket code: fd_falloc()
 * reserves the slot with a larval file that fd_getfile() does not see,
 * fdinsert() publishes it, fdremove() gives the slot back.  The giant
 * lock serialises the table, so fdplock() has nothing left to do.
 */
int		 fd_falloc(struct proc *, struct file **, int *fdp);
void		 fdinsert(struct filedesc *, int fd, int flags, struct file *);
void		 fdremove(struct filedesc *, int fd);
struct file	*fd_getfile_ref(struct filedesc *, int fd);	/* held */
int		 fd_checkclosed(struct filedesc *, int fd, struct file *);
#define fdplock(fdp)		do { } while (0)
#define fdpunlock(fdp)		do { } while (0)
#define fdpassertlocked(fdp)	do { } while (0)
#endif
