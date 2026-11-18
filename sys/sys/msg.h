/* System V message queues; user-visible structs as in OpenBSD's msg.h. */
#ifndef _SYS_MSG_H_
#define _SYS_MSG_H_
#include <sys/ipc.h>

#define MSG_NOERROR	010000

typedef unsigned long	 msgqnum_t;
typedef unsigned long	 msglen_t;

struct msg;

struct msqid_ds {
	struct ipc_perm	msg_perm;
	struct msg	*msg_first;
	struct msg	*msg_last;
	msglen_t	msg_cbytes;
	msgqnum_t	msg_qnum;
	msglen_t	msg_qbytes;
	pid_t		msg_lspid;
	pid_t		msg_lrpid;
	time_t		msg_stime;
	long		msg_pad1;
	time_t		msg_rtime;
	long		msg_pad2;
	time_t		msg_ctime;
	long		msg_pad3;
	long		msg_pad4[4];
};

struct msginfo {
	int	msgmax, msgmni, msgmnb, msgtql, msgssz, msgseg;
};

struct msg_sysctl_info {
	struct msginfo msginfo;
	struct msqid_ds msgids[1];
};

extern struct msginfo msginfo;
#endif
