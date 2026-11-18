/* System V semaphores; user-visible structs as in OpenBSD's sem.h. */
#ifndef _SYS_SEM_H_
#define _SYS_SEM_H_
#include <sys/ipc.h>

#define	KERN_SEMINFO_SEMMNI	1
#define	KERN_SEMINFO_SEMMNS	2
#define	KERN_SEMINFO_SEMMNU	3
#define	KERN_SEMINFO_SEMMSL	4
#define	KERN_SEMINFO_SEMOPM	5
#define	KERN_SEMINFO_SEMUME	6
#define	KERN_SEMINFO_SEMUSZ	7
#define	KERN_SEMINFO_SEMVMX	8
#define	KERN_SEMINFO_SEMAEM	9

struct sem {
	unsigned short	semval;
	pid_t		sempid;
	unsigned short	semncnt;
	unsigned short	semzcnt;
};

struct semid_ds {
	struct ipc_perm	sem_perm;
	struct sem	*sem_base;
	unsigned short	sem_nsems;
	time_t		sem_otime;
	long		sem_pad1;
	time_t		sem_ctime;
	long		sem_pad2;
	long		sem_pad3[4];
};

struct sembuf {
	unsigned short	sem_num;
	short		sem_op;
	short		sem_flg;
};
#define SEM_UNDO	010000

union semun {
	int		val;
	struct semid_ds	*buf;
	unsigned short	*array;
};

#define GETNCNT	3
#define GETPID	4
#define GETVAL	5
#define GETALL	6
#define GETZCNT	7
#define SETVAL	8
#define SETALL	9

#define SEM_A		0200
#define SEM_R		0400

struct seminfo {
	int	semmni, semmns, semmnu, semmsl, semopm, semume, semusz,
		semvmx, semaem;
};

struct sem_sysctl_info {
	struct	seminfo seminfo;
	struct	semid_ds semids[1];
};

#define SEMVMX	32767
#define SEMAEM	16384

extern struct seminfo seminfo;
void	semexit(struct proc *);
#endif
