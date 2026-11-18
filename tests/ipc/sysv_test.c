/*
 * System V IPC tests: shared memory across fork, exec and unrelated
 * processes; semaphores serialising N processes, SEM_UNDO when a holder
 * dies; message queues with types and blocking receive; sysctl info.
 * "sysv_test shmpeer <key>" is the unrelated peer it execs.
 */
#include <sys/types.h>
#include <sys/ipc.h>
#include <sys/msg.h>
#include <sys/sem.h>
#include <sys/shm.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <signal.h>
#include "tutil.h"

#define SHMSZ	(64 * 1024)

static const char *self;

static int
shm_nattch(int id)
{
	struct shmid_ds ds;

	return shmctl(id, IPC_STAT, &ds) == 0 ? ds.shm_nattch : -1;
}

static int
peer(key_t key)
{
	int id = shmget(key, 0, 0);
	char *p;

	if (id == -1 || (p = shmat(id, NULL, 0)) == (void *)-1)
		return 1;
	if (strcmp(p, "from-parent") != 0)
		return 2;
	strlcpy(p + 4096, "peer-ok", 64);
	return shmdt(p) == 0 ? 0 : 3;
}

static void
test_shm(void)
{
	key_t key = 0x5150 + getpid();
	int id, st;
	char *p, *q;
	pid_t pid;

	id = shmget(key, SHMSZ, IPC_CREAT | IPC_EXCL | 0600);
	CHECK("shmget create", id >= 0);
	CHECK("shmget IPC_EXCL again -> EEXIST",
	    shmget(key, SHMSZ, IPC_CREAT | IPC_EXCL | 0600) == -1 &&
	    errno == EEXIST);
	CHECK("shmget by key finds it", shmget(key, 0, 0) == id);
	p = shmat(id, NULL, 0);
	CHECK("shmat", p != (void *)-1);
	CHECK("segment is zero-filled", p[0] == 0 && p[SHMSZ - 1] == 0);
	strlcpy(p, "from-parent", 64);
	CHECK("nattch 1", shm_nattch(id) == 1);

	/* fork: the child inherits the attachment */
	if ((pid = fork()) == 0) {
		if (strcmp(p, "from-parent") != 0)
			_exit(1);
		strlcpy(p + 100, "from-child", 64);
		_exit(shm_nattch(id) == 2 ? 0 : 2);
	}
	waitpid(pid, &st, 0);
	CHECK("child sees parent's data, nattch 2 in child",
	    WIFEXITED(st) && WEXITSTATUS(st) == 0);
	CHECK("parent sees child's write", strcmp(p + 100, "from-child") == 0);
	CHECK("child's exit detached it (nattch 1)", shm_nattch(id) == 1);

	/* an unrelated process (exec'd) attaches by key */
	if ((pid = fork()) == 0) {
		char k[32];
		snprintf(k, sizeof(k), "%ld", (long)key);
		execl(self, self, "shmpeer", k, (char *)NULL);
		_exit(127);
	}
	waitpid(pid, &st, 0);
	CHECK("unrelated process shares the segment", WIFEXITED(st) &&
	    WEXITSTATUS(st) == 0 && strcmp(p + 4096, "peer-ok") == 0);

	/* exec detaches */
	if ((pid = fork()) == 0) {
		execl("/bin/sleep", "sleep", "1", (char *)NULL);
		_exit(127);
	}
	usleep(400000);
	CHECK("exec detached the inherited attachment", shm_nattch(id) == 1);
	waitpid(pid, &st, 0);

	/* read-only attach faults on write */
	if ((pid = fork()) == 0) {
		char *r = shmat(id, NULL, SHM_RDONLY);
		if (r == (void *)-1 || strcmp(r, "from-parent") != 0)
			_exit(1);
		r[0] = 'X';
		_exit(2);
	}
	waitpid(pid, &st, 0);
	CHECK("SHM_RDONLY: write -> SIGSEGV", WIFSIGNALED(st) &&
	    (WTERMSIG(st) == SIGSEGV || WTERMSIG(st) == SIGBUS));

	/* second attach at a fixed address */
	q = shmat(id, p + 2 * SHMSZ, 0);
	CHECK("shmat at a chosen address", q == p + 2 * SHMSZ &&
	    strcmp(q, "from-parent") == 0 && shm_nattch(id) == 2);
	CHECK("shmdt", shmdt(q) == 0 && shm_nattch(id) == 1);
	CHECK("shmdt of a non-attached address -> EINVAL",
	    shmdt(q) == -1 && errno == EINVAL);

	/* IPC_RMID while attached: lives until the last detach */
	CHECK("IPC_RMID while attached", shmctl(id, IPC_RMID, NULL) == 0);
	CHECK("  key no longer finds it", shmget(key, 0, 0) == -1 &&
	    errno == ENOENT);
	CHECK("  still usable", strcmp(p, "from-parent") == 0);
	shmdt(p);
	struct shmid_ds ds;
	CHECK("  gone after the last detach",
	    shmctl(id, IPC_STAT, &ds) == -1 && errno == EINVAL);
}

static void
semop1(int id, int op, int flg)
{
	struct sembuf sb = { 0, (short)op, (short)flg };

	while (semop(id, &sb, 1) == -1 && errno == EINTR)
		;
}

static void
test_sem(void)
{
	int sid, mid, st, n = 6, iters = 300, ok = 1;
	volatile int *counter;
	pid_t pids[6], pid;

	sid = semget(IPC_PRIVATE, 1, 0600);
	CHECK("semget", sid >= 0);
	CHECK("SETVAL 1", semctl(sid, 0, SETVAL, 1) == 0 &&
	    semctl(sid, 0, GETVAL) == 1);
	mid = shmget(IPC_PRIVATE, 4096, 0600);
	counter = shmat(mid, NULL, 0);
	shmctl(mid, IPC_RMID, NULL);
	*counter = 0;
	for (int k = 0; k < n; k++)
		if ((pids[k] = fork()) == 0) {
			for (int i = 0; i < iters; i++) {
				semop1(sid, -1, SEM_UNDO);
				int v = *counter;
				for (volatile int d = 0; d < 200; d++)
					;
				*counter = v + 1;
				semop1(sid, 1, SEM_UNDO);
			}
			_exit(0);
		}
	for (int k = 0; k < n; k++) {
		waitpid(pids[k], &st, 0);
		if (!WIFEXITED(st) || WEXITSTATUS(st))
			ok = 0;
	}
	CHECK("6 processes x 300 increments under the semaphore",
	    ok && *counter == n * iters);
	printf("  counter %d (want %d)\n", *counter, n * iters);

	/* holder dies: SEM_UNDO gives the semaphore back */
	if ((pid = fork()) == 0) {
		semop1(sid, -1, SEM_UNDO);
		kill(getpid(), SIGKILL);
		for (;;)
			pause();
	}
	waitpid(pid, &st, 0);
	CHECK("SEM_UNDO on SIGKILL of the holder", WIFSIGNALED(st) &&
	    semctl(sid, 0, GETVAL) == 1);

	struct sembuf take = { 0, -1, IPC_NOWAIT };
	CHECK("take it", semop(sid, &take, 1) == 0);
	CHECK("IPC_NOWAIT on 0 -> EAGAIN", semop(sid, &take, 1) == -1 &&
	    errno == EAGAIN);

	/* a blocked waiter wakes when the value goes up */
	if ((pid = fork()) == 0) {
		struct sembuf w = { 0, -1, 0 };
		_exit(semop(sid, &w, 1) == 0 ? 0 : 1);
	}
	usleep(300000);
	CHECK("waiter is counted (GETNCNT)", semctl(sid, 0, GETNCNT) == 1);
	semop1(sid, 1, 0);
	waitpid(pid, &st, 0);
	CHECK("blocked semop woken by +1", WIFEXITED(st) &&
	    WEXITSTATUS(st) == 0 && semctl(sid, 0, GETVAL) == 0);

	/* IPC_RMID wakes sleepers with EIDRM */
	if ((pid = fork()) == 0) {
		struct sembuf w = { 0, -1, 0 };
		_exit(semop(sid, &w, 1) == -1 && errno == EIDRM ? 0 : 1);
	}
	usleep(300000);
	CHECK("IPC_RMID", semctl(sid, 0, IPC_RMID) == 0);
	waitpid(pid, &st, 0);
	CHECK("  sleeper gets EIDRM", WIFEXITED(st) && WEXITSTATUS(st) == 0);

	/* multi-semaphore set, all-or-nothing */
	unsigned short vals[3] = { 1, 0, 5 }, out[3];
	sid = semget(IPC_PRIVATE, 3, 0600);
	semctl(sid, 0, SETALL, vals);
	struct sembuf two[2] = { { 0, -1, IPC_NOWAIT }, { 1, -1, IPC_NOWAIT } };
	CHECK("vector that would block -> EAGAIN, nothing applied",
	    semop(sid, two, 2) == -1 && errno == EAGAIN &&
	    semctl(sid, 0, GETVAL) == 1);
	semctl(sid, 0, GETALL, out);
	CHECK("SETALL/GETALL", out[0] == 1 && out[1] == 0 && out[2] == 5);
	semctl(sid, 0, IPC_RMID);
	shmdt((void *)counter);
}

struct m {
	long	mtype;
	char	mtext[64];
};

static void
test_msg(void)
{
	struct m m;
	int q, st;
	pid_t pid;
	long t0;

	q = msgget(IPC_PRIVATE, 0600);
	CHECK("msgget", q >= 0);
	for (int t = 3; t >= 1; t--) {
		m.mtype = t;
		snprintf(m.mtext, sizeof(m.mtext), "type-%d", t);
		msgsnd(q, &m, strlen(m.mtext) + 1, 0);
	}
	CHECK("msgrcv type 2", msgrcv(q, &m, sizeof(m.mtext), 2, 0) == 7 &&
	    m.mtype == 2 && strcmp(m.mtext, "type-2") == 0);
	CHECK("msgrcv type 0 = first in queue",
	    msgrcv(q, &m, sizeof(m.mtext), 0, 0) == 7 && m.mtype == 3);
	m.mtype = 5;
	msgsnd(q, &m, 7, 0);
	CHECK("msgrcv type -4 = lowest <= 4",
	    msgrcv(q, &m, sizeof(m.mtext), -4, 0) == 7 && m.mtype == 1);
	CHECK("msgrcv too small -> E2BIG", msgrcv(q, &m, 3, 0, 0) == -1 &&
	    errno == E2BIG);
	CHECK("MSG_NOERROR truncates", msgrcv(q, &m, 3, 0, MSG_NOERROR) == 3);
	CHECK("empty + IPC_NOWAIT -> ENOMSG",
	    msgrcv(q, &m, sizeof(m.mtext), 0, IPC_NOWAIT) == -1 &&
	    errno == ENOMSG);

	if ((pid = fork()) == 0) {
		usleep(500000);
		m.mtype = 9;
		strlcpy(m.mtext, "late", sizeof(m.mtext));
		_exit(msgsnd(q, &m, 5, 0) == 0 ? 0 : 1);
	}
	t0 = now_ms();
	CHECK("blocking msgrcv waits for the sender",
	    msgrcv(q, &m, sizeof(m.mtext), 9, 0) == 5 &&
	    strcmp(m.mtext, "late") == 0 && now_ms() - t0 >= 300);
	waitpid(pid, &st, 0);

	int sent = 0;
	m.mtype = 1;
	while (msgsnd(q, &m, 60, IPC_NOWAIT) == 0 && sent < 1000)
		sent++;
	CHECK("full queue + IPC_NOWAIT -> EAGAIN", errno == EAGAIN &&
	    sent > 0 && sent < 1000);
	struct msqid_ds ds;
	CHECK("IPC_STAT counts", msgctl(q, IPC_STAT, &ds) == 0 &&
	    (int)ds.msg_qnum == sent && ds.msg_cbytes == (msglen_t)sent * 60);

	if ((pid = fork()) == 0) {
		_exit(msgrcv(q, &m, sizeof(m.mtext), 77, 0) == -1 &&
		    errno == EIDRM ? 0 : 1);
	}
	usleep(300000);
	CHECK("msgctl IPC_RMID", msgctl(q, IPC_RMID, NULL) == 0);
	waitpid(pid, &st, 0);
	CHECK("  blocked receiver gets EIDRM", WIFEXITED(st) &&
	    WEXITSTATUS(st) == 0);
}

static void
test_sysctl(void)
{
	/* the tables ipcs(1) reads */
	{
		int m[3] = { CTL_KERN, KERN_SYSVIPC_INFO, KERN_SYSVIPC_SHM_INFO };
		size_t l = 0;
		int id = shmget(IPC_PRIVATE, 8192, 0600), found = 0;
		struct shm_sysctl_info *si;
		sysctl(m, 3, NULL, &l, NULL, 0);
		si = malloc(l);
		int r = sysctl(m, 3, si, &l, NULL, 0);
		printf("  shm info: r=%d len=%zu shmmni=%d\n", r, l,
		    r == 0 ? si->shminfo.shmmni : -1);
		for (int i = 0; r == 0 && i < si->shminfo.shmmni; i++)
			if (si->shmids[i].shm_cpid == getpid() &&
			    ((si->shmids[i].shm_perm.seq << 16) | i) == id)
				found = 1;
		CHECK("kern.sysvipc_info shm table has our segment", found);
		shmctl(id, IPC_RMID, NULL);
		free(si);
	}

	int mib[3] = { CTL_KERN, KERN_SEMINFO, KERN_SEMINFO_SEMMNI }, v = 0;
	size_t len = sizeof(v);

	CHECK("kern.seminfo.semmni", sysctl(mib, 3, &v, &len, NULL, 0) == 0 &&
	    v > 0);
	mib[1] = KERN_SHMINFO;
	mib[2] = KERN_SHMINFO_SHMMAX;
	CHECK("kern.shminfo.shmmax", sysctl(mib, 3, &v, &len, NULL, 0) == 0 &&
	    v >= SHMSZ);
	mib[1] = KERN_SYSVSHM;
	CHECK("kern.sysvshm", sysctl(mib, 2, &v, &len, NULL, 0) == 0 &&
	    v == 1);
}

int
main(int argc, char *argv[])
{
	self = argv[0];
	if (argc == 2 && strcmp(argv[1], "mkipc") == 0) {
		/* leave one of each with key 1234 (0x4d2) for ipcs/ipcrm */
		return msgget(1234, IPC_CREAT | 0600) == -1 ||
		    shmget(1234, 8192, IPC_CREAT | 0600) == -1 ||
		    semget(1234, 2, IPC_CREAT | 0600) == -1;
	}
	if (argc == 3 && strcmp(argv[1], "shmpeer") == 0)
		return peer((key_t)strtol(argv[2], NULL, 10));
	setvbuf(stdout, NULL, _IONBF, 0);
	test_shm();
	test_sem();
	test_msg();
	test_sysctl();
	return t_done("sysv_test");
}
