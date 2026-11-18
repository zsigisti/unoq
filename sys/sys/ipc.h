/*
 * System V IPC (after OpenBSD's ipc.h; struct ipc_perm must match
 * userland exactly).
 */
#ifndef _SYS_IPC_H_
#define _SYS_IPC_H_
#include <sys/types.h>

struct ipc_perm {
	uid_t		cuid;	/* creator user id */
	gid_t		cgid;	/* creator group id */
	uid_t		uid;	/* user id */
	gid_t		gid;	/* group id */
	mode_t		mode;	/* r/w permission */
	unsigned short	seq;	/* sequence # (to generate unique id) */
	key_t		key;	/* user specified msg/sem/shm key */
};

#define	IPC_R		000400	/* read permission */
#define	IPC_W		000200	/* write/alter permission */
#define	IPC_M		010000	/* permission to change control info */

#define	IPC_CREAT	001000	/* create entry if key does not exist */
#define	IPC_EXCL	002000	/* fail if key exists */
#define	IPC_NOWAIT	004000	/* error if request must wait */

#define	IPC_PRIVATE	(key_t)0

#define	IPC_RMID	0	/* remove identifier */
#define	IPC_SET		1	/* set options */
#define	IPC_STAT	2	/* get options */

#define	IPCID_TO_IX(id)		((id) & 0xffff)
#define	IPCID_TO_SEQ(id)	(((id) >> 16) & 0xffff)
#define	IXSEQ_TO_IPCID(ix,perm)	(((perm.seq) << 16) | (ix & 0xffff))

struct ucred;
struct proc;
int	ipcperm(struct ucred *, struct ipc_perm *, int);
time_t	sysv_now(void);

/* sysctl names (OpenBSD) */
#define	KERN_SYSVMSG		34
#define	KERN_SYSVSEM		35
#define	KERN_SYSVSHM		36
#define	KERN_SYSVIPC_INFO	51
#define	KERN_SEMINFO		61
#define	KERN_SHMINFO		62
#define	KERN_SYSVIPC_MSG_INFO	1
#define	KERN_SYSVIPC_SEM_INFO	2
#define	KERN_SYSVIPC_SHM_INFO	3
int	sysctl_sysvipc(int *, u_int, void *, size_t *);
int	sysctl_sysvmsg(void *, size_t *);
int	sysctl_sysvsem(int *, u_int, void *, size_t *);
int	sysctl_sysvshm(int *, u_int, void *, size_t *);
int	sysctl_out(void *uold, size_t *oldlen, const void *, size_t);
int	sysvipc_dump(void *, size_t *, const void *, size_t, const void *,
	    size_t, int);
#endif
