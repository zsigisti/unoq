/*
 * System V message queues, with OpenBSD's limits and semantics
 * (sysv_msg.c there keeps messages in mbufs; here each message is one
 * malloc'd block).
 */
#include <sys/systm.h>
#include <sys/malloc.h>
#include <sys/rwlock.h>
#include <sys/proc.h>
#include <sys/queue.h>
#include <sys/ipc.h>
#include <sys/msg.h>
#include <machine/cpu.h>


static struct rwlock msg_lock = RWLOCK_INITIALIZER("sysvmsg");
#define MSGSSZ	8
#define MSGSEG	2048
#define MSGMNI	40
#define MSGMNB	2048
#define MSGTQL	40

struct msginfo msginfo = {
	MSGSSZ * MSGSEG,	/* msgmax */
	MSGMNI,
	MSGMNB,
	MSGTQL,
	MSGSSZ,
	MSGSEG,
};

struct kmsg {
	TAILQ_ENTRY(kmsg) m_next;
	long		m_type;
	size_t		m_len;
	char		m_data[];
};

struct msgq {
	struct msqid_ds	ds;
	TAILQ_HEAD(, kmsg) msgs;
};

static struct msgq *msqs[MSGMNI];
static u_short msgseq[MSGMNI];
static int msgtotal;		/* messages in the system */
static size_t msgbytes;		/* bytes in the system */

static struct msgq *
msq_find(int id)
{
	int ix = IPCID_TO_IX(id);
	struct msgq *q;

	if (ix < 0 || ix >= MSGMNI || (q = msqs[ix]) == NULL)
		return NULL;
	if (q->ds.msg_perm.seq != IPCID_TO_SEQ(id))
		return NULL;
	return q;
}

static void
msg_free(struct msgq *q, struct kmsg *m)
{
	TAILQ_REMOVE(&q->msgs, m, m_next);
	q->ds.msg_cbytes -= m->m_len;
	q->ds.msg_qnum--;
	msgtotal--;
	msgbytes -= m->m_len;
	free(m, M_DEVBUF, sizeof(*m) + m->m_len);
}

static int
sys_msgget_l(struct proc *p, uint64_t *args, register_t *retval)
{
	key_t key = (key_t)args[0];
	int flg = (int)args[1], ix, err;
	struct msgq *q;

	if (key != IPC_PRIVATE) {
		for (ix = 0; ix < MSGMNI; ix++)
			if (msqs[ix] && msqs[ix]->ds.msg_perm.key == key)
				break;
		if (ix < MSGMNI) {
			q = msqs[ix];
			if ((flg & (IPC_CREAT | IPC_EXCL)) ==
			    (IPC_CREAT | IPC_EXCL))
				return EEXIST;
			if ((err = ipcperm(p->p_ucred, &q->ds.msg_perm,
			    flg & 0700)) != 0)
				return err;
			retval[0] = IXSEQ_TO_IPCID(ix, q->ds.msg_perm);
			return 0;
		}
		if (!(flg & IPC_CREAT))
			return ENOENT;
	}
	for (ix = 0; ix < MSGMNI && msqs[ix]; ix++)
		;
	if (ix == MSGMNI)
		return ENOSPC;
	q = malloc(sizeof(*q), M_DEVBUF, M_WAITOK | M_ZERO);
	if (msqs[ix] != NULL) {
		free(q, M_DEVBUF, sizeof(*q));
		return EAGAIN;
	}
	TAILQ_INIT(&q->msgs);
	q->ds.msg_perm.key = key;
	q->ds.msg_perm.cuid = q->ds.msg_perm.uid = p->p_ucred->cr_uid;
	q->ds.msg_perm.cgid = q->ds.msg_perm.gid = p->p_ucred->cr_gid;
	q->ds.msg_perm.mode = flg & 0777;
	q->ds.msg_perm.seq = msgseq[ix] = (msgseq[ix] + 1) & 0x7fff;
	q->ds.msg_qbytes = msginfo.msgmnb;
	q->ds.msg_ctime = sysv_now();
	msqs[ix] = q;
	retval[0] = IXSEQ_TO_IPCID(ix, q->ds.msg_perm);
	return 0;
}

static int
sys_msgsnd_l(struct proc *p, uint64_t *args, register_t *retval)
{
	int id = (int)args[0], flg = (int)args[3], err;
	const char *uptr = (const char *)args[1];
	size_t len = (size_t)args[2];
	struct msgq *q;
	struct kmsg *m;
	long type;

	if ((q = msq_find(id)) == NULL)
		return EINVAL;
	if ((err = ipcperm(p->p_ucred, &q->ds.msg_perm, IPC_W)) != 0)
		return err;
	if (len > (size_t)msginfo.msgmax || len > q->ds.msg_qbytes)
		return EINVAL;
	if ((err = copyin(uptr, &type, sizeof(type))) != 0)
		return err;
	if (type < 1)
		return EINVAL;
	m = malloc(sizeof(*m) + len, M_DEVBUF, M_WAITOK);
	m->m_type = type;
	m->m_len = len;
	if ((err = copyin(uptr + sizeof(long), m->m_data, len)) != 0)
		goto bad;
	/* wait for room in the queue and in the system */
	for (;;) {
		if ((q = msq_find(id)) == NULL) {
			err = EIDRM;
			goto bad;
		}
		if (q->ds.msg_cbytes + len <= q->ds.msg_qbytes &&
		    msgtotal < msginfo.msgtql &&
		    msgbytes + len <= (size_t)msginfo.msgmax * 4)
			break;
		if (flg & IPC_NOWAIT) {
			err = EAGAIN;
			goto bad;
		}
		if ((err = rwsleep(q, &msg_lock, PCATCH, "msgwait", 0)) != 0) {
			err = msq_find(id) ? EINTR : EIDRM;
			goto bad;
		}
	}
	TAILQ_INSERT_TAIL(&q->msgs, m, m_next);
	q->ds.msg_cbytes += len;
	q->ds.msg_qnum++;
	msgtotal++;
	msgbytes += len;
	q->ds.msg_lspid = p->p_p->ps_pid;
	q->ds.msg_stime = sysv_now();
	wakeup(q);
	retval[0] = 0;
	return 0;
bad:
	free(m, M_DEVBUF, sizeof(*m) + len);
	return err;
}

static int
sys_msgrcv_l(struct proc *p, uint64_t *args, register_t *retval)
{
	int id = (int)args[0], flg = (int)args[4], err;
	char *uptr = (char *)args[1];
	size_t size = (size_t)args[2], n;
	long type = (long)args[3];
	struct msgq *q;
	struct kmsg *m, *best;

	if ((q = msq_find(id)) == NULL)
		return EINVAL;
	if ((err = ipcperm(p->p_ucred, &q->ds.msg_perm, IPC_R)) != 0)
		return err;
	for (;;) {
		best = NULL;
		TAILQ_FOREACH(m, &q->msgs, m_next) {
			if (type == 0 || m->m_type == type) {
				best = m;
				break;
			}
			/* negative: lowest type <= |type| */
			if (type < 0 && m->m_type <= -type &&
			    (best == NULL || m->m_type < best->m_type))
				best = m;
		}
		if (best) {
			if (best->m_len > size && !(flg & MSG_NOERROR))
				return E2BIG;
			break;
		}
		if (flg & IPC_NOWAIT)
			return ENOMSG;
		if ((err = rwsleep(q, &msg_lock, PCATCH, "msgwait", 0)) != 0)
			return msq_find(id) == q ? EINTR : EIDRM;
		if (msq_find(id) != q)
			return EIDRM;
	}
	n = MIN(size, best->m_len);
	if ((err = copyout(&best->m_type, uptr, sizeof(long))) != 0 ||
	    (err = copyout(best->m_data, uptr + sizeof(long), n)) != 0)
		return err;	/* the message stays queued, as in OpenBSD */
	if (msq_find(id) != q)
		return EIDRM;
	msg_free(q, best);
	q->ds.msg_lrpid = p->p_p->ps_pid;
	q->ds.msg_rtime = sysv_now();
	wakeup(q);
	retval[0] = n;
	return 0;
}

static int
sys_msgctl_l(struct proc *p, uint64_t *args, register_t *retval)
{
	int id = (int)args[0], cmd = (int)args[1], err;
	void *ubuf = (void *)args[2];
	struct msqid_ds ds;
	struct msgq *q;
	struct kmsg *m;

	if ((q = msq_find(id)) == NULL)
		return EINVAL;
	switch (cmd) {
	case IPC_RMID:
		if ((err = ipcperm(p->p_ucred, &q->ds.msg_perm, IPC_M)) != 0)
			return err;
		while ((m = TAILQ_FIRST(&q->msgs)) != NULL)
			msg_free(q, m);
		msqs[IPCID_TO_IX(id)] = NULL;
		wakeup(q);		/* sleepers see EIDRM */
		free(q, M_DEVBUF, sizeof(*q));
		return 0;
	case IPC_SET:
		if ((err = ipcperm(p->p_ucred, &q->ds.msg_perm, IPC_M)) != 0)
			return err;
		if ((err = copyin(ubuf, &ds, sizeof(ds))) != 0)
			return err;
		if ((q = msq_find(id)) == NULL)
			return EIDRM;
		if (ds.msg_qbytes > q->ds.msg_qbytes &&
		    (err = suser(p)) != 0)
			return err;
		if (ds.msg_qbytes > (msglen_t)msginfo.msgmnb)
			ds.msg_qbytes = msginfo.msgmnb;
		if (ds.msg_qbytes == 0)
			return EINVAL;
		q->ds.msg_perm.uid = ds.msg_perm.uid;
		q->ds.msg_perm.gid = ds.msg_perm.gid;
		q->ds.msg_perm.mode = (q->ds.msg_perm.mode & ~0777) |
		    (ds.msg_perm.mode & 0777);
		q->ds.msg_qbytes = ds.msg_qbytes;
		q->ds.msg_ctime = sysv_now();
		wakeup(q);
		return 0;
	case IPC_STAT:
		if ((err = ipcperm(p->p_ucred, &q->ds.msg_perm, IPC_R)) != 0)
			return err;
		ds = q->ds;
		ds.msg_first = ds.msg_last = NULL;
		return copyout(&ds, ubuf, sizeof(ds));
	}
	return EINVAL;
}

static int
sysctl_sysvmsg_l(void *uold, size_t *oldlen)
{
	struct msqid_ds *ds;
	int err;

	ds = malloc(MSGMNI * sizeof(*ds), M_TEMP, M_WAITOK | M_ZERO);
	for (int i = 0; i < MSGMNI; i++)
		if (msqs[i]) {
			ds[i] = msqs[i]->ds;
			ds[i].msg_first = ds[i].msg_last = NULL;
		}
	err = sysvipc_dump(uold, oldlen, &msginfo, sizeof(msginfo), ds,
	    sizeof(*ds), MSGMNI);
	free(ds, M_TEMP, MSGMNI * sizeof(*ds));
	return err;
}

/* everything above runs with msg_lock held (a sleeping rwlock: copyin may fault) */

int
sys_msgget(struct proc *p, uint64_t *args, register_t *retval)
{
	int r;

	rw_enter_write(&msg_lock);
	r = sys_msgget_l(p, args, retval);
	rw_exit_write(&msg_lock);
	return r;
}

int
sys_msgsnd(struct proc *p, uint64_t *args, register_t *retval)
{
	int r;

	rw_enter_write(&msg_lock);
	r = sys_msgsnd_l(p, args, retval);
	rw_exit_write(&msg_lock);
	return r;
}

int
sys_msgrcv(struct proc *p, uint64_t *args, register_t *retval)
{
	int r;

	rw_enter_write(&msg_lock);
	r = sys_msgrcv_l(p, args, retval);
	rw_exit_write(&msg_lock);
	return r;
}

int
sys_msgctl(struct proc *p, uint64_t *args, register_t *retval)
{
	int r;

	rw_enter_write(&msg_lock);
	r = sys_msgctl_l(p, args, retval);
	rw_exit_write(&msg_lock);
	return r;
}

int
sysctl_sysvmsg(void *uold, size_t *oldlen)
{
	int r;

	rw_enter_write(&msg_lock);
	r = sysctl_sysvmsg_l(uold, oldlen);
	rw_exit_write(&msg_lock);
	return r;
}
