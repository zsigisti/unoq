#ifndef _SYS_FILEDESC_H_
#define _SYS_FILEDESC_H_
#include <sys/param.h>

#define NDFILE		64
#define UF_EXCLOSE	0x01

struct file;
struct proc;

struct filedesc {
	int		 fd_refs;
	int		 fd_nfiles;		/* slots allocated */
	struct file	**fd_ofiles;
	char		*fd_ofileflags;
	int		 fd_lastfile;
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
#endif
