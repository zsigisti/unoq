/* System V shared memory; user-visible structs as in OpenBSD's shm.h. */
#ifndef _SYS_SHM_H_
#define _SYS_SHM_H_
#include <sys/ipc.h>

#define KERN_SHMINFO_SHMMAX	1
#define KERN_SHMINFO_SHMMIN	2
#define KERN_SHMINFO_SHMMNI	3
#define KERN_SHMINFO_SHMSEG	4
#define KERN_SHMINFO_SHMALL	5

#define	SHM_RDONLY	010000	/* attach read-only */
#define	SHM_RND		020000	/* round attach address to SHMLBA */
#define	SHM_LOCK	3
#define	SHM_UNLOCK	4
#define	SHMLBA		(1U << 12)

typedef short		shmatt_t;

struct shmid_ds {
	struct ipc_perm	shm_perm;
	int		shm_segsz;
	pid_t		shm_lpid;
	pid_t		shm_cpid;
	shmatt_t	shm_nattch;
	time_t		shm_atime;
	long		__shm_atimensec;
	time_t		shm_dtime;
	long		__shm_dtimensec;
	time_t		shm_ctime;
	long		__shm_ctimensec;
	void		*shm_internal;
};

struct shminfo {
	int	shmmax;		/* max segment size (bytes) */
	int	shmmin;		/* min segment size (bytes) */
	int	shmmni;		/* max identifiers */
	int	shmseg;		/* max segments per process */
	int	shmall;		/* max total (pages) */
};

struct shm_sysctl_info {
	struct	shminfo shminfo;
	struct	shmid_ds shmids[1];
};

struct vmspace;
extern struct shminfo shminfo;
void	shmfork(struct vmspace *, struct vmspace *);
void	shmexit(struct vmspace *);
#endif
