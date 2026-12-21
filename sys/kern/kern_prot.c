/* Process identity: ids, groups, sessions. */
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/tty.h>
#include <sys/rwlock.h>
#include <machine/cpu.h>

#define SYSARGS	struct proc *p, uint64_t *args, register_t *retval

int sys_getpid(SYSARGS) { retval[0] = p->p_p->ps_pid; return 0; }
int
sys_getppid(SYSARGS)
{
	struct process *pp;

	PROCTREE_LOCK();	/* the parent may exit and give us to init */
	pp = p->p_p->ps_pptr;
	retval[0] = pp ? pp->ps_pid : 0;
	PROCTREE_UNLOCK();
	return 0;
}
int sys_getuid(SYSARGS) { retval[0] = p->p_ucred->cr_ruid; return 0; }
int sys_geteuid(SYSARGS) { retval[0] = p->p_ucred->cr_uid; return 0; }
int sys_getgid(SYSARGS) { retval[0] = p->p_ucred->cr_rgid; return 0; }
int sys_getegid(SYSARGS) { retval[0] = p->p_ucred->cr_gid; return 0; }
int sys_getthrid(SYSARGS) { retval[0] = p->p_tid; return 0; }
int sys_issetugid(SYSARGS) { retval[0] = (p->p_p->ps_flags & PS_SUGID) != 0; return 0; }
int
sys_getpgrp(SYSARGS)
{
	PROCTREE_LOCK();
	retval[0] = p->p_p->ps_pgrp->pg_id;
	PROCTREE_UNLOCK();
	return 0;
}

int
sys_getpgid(SYSARGS)
{
	struct process *t;
	int err = 0;

	PROCTREE_LOCK();
	t = args[0] ? prfind((pid_t)args[0]) : p->p_p;
	if (t == NULL)
		err = ESRCH;
	else
		retval[0] = t->ps_pgrp->pg_id;
	PROCTREE_UNLOCK();
	return err;
}

int
sys_getsid(SYSARGS)
{
	struct process *t;
	int err = 0;

	PROCTREE_LOCK();
	t = args[0] ? prfind((pid_t)args[0]) : p->p_p;
	if (t == NULL)
		err = ESRCH;
	else
		retval[0] = t->ps_pgrp->pg_session->s_sid;
	PROCTREE_UNLOCK();
	return err;
}

int
sys_setsid(SYSARGS)
{
	struct pgrp_prealloc pa;
	int err = 0;

	pgrp_prealloc(&pa, 1);
	PROCTREE_LOCK();
	if (p->p_p->ps_pgrp->pg_id == p->p_p->ps_pid || pgfind(p->p_p->ps_pid))
		err = EPERM;
	else
		enterpgrp_locked(p->p_p, p->p_p->ps_pid, 1, &pa);
	PROCTREE_UNLOCK();
	pgrp_prealloc_free(&pa);
	if (err == 0)
		retval[0] = p->p_p->ps_pid;
	return err;
}

int
sys_setpgid(SYSARGS)
{
	pid_t pid = (pid_t)args[0], pgid = (pid_t)args[1];
	struct process *pr = p->p_p, *t;
	struct pgrp *pg;
	struct pgrp_prealloc pa;
	int err = 0;

	if (pgid < 0)
		return EINVAL;
	pgrp_prealloc(&pa, 0);
	PROCTREE_LOCK();
	if (pid == 0 || pid == pr->ps_pid)
		t = pr;
	else {
		t = prfind(pid);
		if (t == NULL || t->ps_pptr != pr)
			err = ESRCH;
		else if (t->ps_pgrp->pg_session != pr->ps_pgrp->pg_session)
			err = EPERM;
		else if (t->ps_flags & PS_EXEC)
			err = EACCES;
	}
	if (err == 0 && t->ps_pgrp->pg_session->s_leader == t)
		err = EPERM;
	if (err == 0) {
		if (pgid == 0)
			pgid = t->ps_pid;
		if (pgid != t->ps_pid) {
			pg = pgfind(pgid);
			if (pg == NULL ||
			    pg->pg_session != pr->ps_pgrp->pg_session)
				err = EPERM;
		}
	}
	if (err == 0)
		err = enterpgrp_locked(t, pgid, 0, &pa);
	PROCTREE_UNLOCK();
	pgrp_prealloc_free(&pa);
	return err;
}

static int
setcred(struct proc *p, void (*f)(struct ucred *, uint64_t *), uint64_t *args)
{
	struct ucred *cr = crdup(p->p_ucred);
	f(cr, args);
	proc_setcred(p, cr);
	return 0;
}


static void f_setuid(struct ucred *c, uint64_t *a) { c->cr_uid = c->cr_ruid = c->cr_svuid = (uid_t)a[0]; }
static void f_seteuid(struct ucred *c, uint64_t *a) { c->cr_uid = (uid_t)a[0]; }
static void f_setgid(struct ucred *c, uint64_t *a) { c->cr_gid = c->cr_rgid = c->cr_svgid = (gid_t)a[0]; }
static void f_setegid(struct ucred *c, uint64_t *a) { c->cr_gid = (gid_t)a[0]; }

static int
do_setuid(SYSARGS)
{
	uid_t uid = (uid_t)args[0];
	struct ucred *c = p->p_ucred;

	if (uid != c->cr_ruid && uid != c->cr_svuid && suser(p))
		return EPERM;
	if (c->cr_uid != 0) {
		/* unprivileged: only the effective id changes */
		return setcred(p, f_seteuid, args);
	}
	return setcred(p, f_setuid, args);
}

static int
do_seteuid(SYSARGS)
{
	uid_t uid = (uid_t)args[0];
	struct ucred *c = p->p_ucred;

	if (uid != c->cr_ruid && uid != c->cr_svuid && suser(p))
		return EPERM;
	return setcred(p, f_seteuid, args);
}

static int
do_setgid(SYSARGS)
{
	gid_t gid = (gid_t)args[0];
	struct ucred *c = p->p_ucred;

	if (gid != c->cr_rgid && gid != c->cr_svgid && suser(p))
		return EPERM;
	if (c->cr_uid != 0)
		return setcred(p, f_setegid, args);
	return setcred(p, f_setgid, args);
}

static int
do_setegid(SYSARGS)
{
	gid_t gid = (gid_t)args[0];
	struct ucred *c = p->p_ucred;

	if (gid != c->cr_rgid && gid != c->cr_svgid && suser(p))
		return EPERM;
	return setcred(p, f_setegid, args);
}

static void
f_setresuid(struct ucred *c, uint64_t *a)
{
	if ((uid_t)a[0] != (uid_t)-1) c->cr_ruid = (uid_t)a[0];
	if ((uid_t)a[1] != (uid_t)-1) c->cr_uid = (uid_t)a[1];
	if ((uid_t)a[2] != (uid_t)-1) c->cr_svuid = (uid_t)a[2];
}

static void
f_setresgid(struct ucred *c, uint64_t *a)
{
	if ((gid_t)a[0] != (gid_t)-1) c->cr_rgid = (gid_t)a[0];
	if ((gid_t)a[1] != (gid_t)-1) c->cr_gid = (gid_t)a[1];
	if ((gid_t)a[2] != (gid_t)-1) c->cr_svgid = (gid_t)a[2];
}

static int
id_allowed(uid_t want, uid_t r, uid_t e, uid_t s)
{
	return want == (uid_t)-1 || want == r || want == e || want == s;
}

static int
do_setresuid(SYSARGS)
{
	struct ucred *c = p->p_ucred;

	for (int i = 0; i < 3; i++)
		if (!id_allowed((uid_t)args[i], c->cr_ruid, c->cr_uid,
		    c->cr_svuid) && suser(p))
			return EPERM;
	return setcred(p, f_setresuid, args);
}

static int
do_setresgid(SYSARGS)
{
	struct ucred *c = p->p_ucred;

	for (int i = 0; i < 3; i++)
		if (!id_allowed((gid_t)args[i], c->cr_rgid, c->cr_gid,
		    c->cr_svgid) && suser(p))
			return EPERM;
	return setcred(p, f_setresgid, args);
}

static int
do_setreuid(SYSARGS)
{
	uint64_t a[3] = { args[0], args[1], (uint64_t)-1 };
	return do_setresuid(p, a, retval);
}

static int
do_setregid(SYSARGS)
{
	uint64_t a[3] = { args[0], args[1], (uint64_t)-1 };
	return do_setresgid(p, a, retval);
}

int
sys_getresuid(SYSARGS)
{
	struct ucred *c = p->p_ucred;
	int err = 0;
	if (args[0]) err = copyout(&c->cr_ruid, (void *)args[0], sizeof(uid_t));
	if (!err && args[1]) err = copyout(&c->cr_uid, (void *)args[1], sizeof(uid_t));
	if (!err && args[2]) err = copyout(&c->cr_svuid, (void *)args[2], sizeof(uid_t));
	return err;
}

int
sys_getresgid(SYSARGS)
{
	struct ucred *c = p->p_ucred;
	int err = 0;
	if (args[0]) err = copyout(&c->cr_rgid, (void *)args[0], sizeof(gid_t));
	if (!err && args[1]) err = copyout(&c->cr_gid, (void *)args[1], sizeof(gid_t));
	if (!err && args[2]) err = copyout(&c->cr_svgid, (void *)args[2], sizeof(gid_t));
	return err;
}

int
sys_getgroups(SYSARGS)
{
	int n = (int)args[0];
	struct ucred *c = p->p_ucred;

	if (n == 0) {
		retval[0] = c->cr_ngroups;
		return 0;
	}
	if (n < c->cr_ngroups)
		return EINVAL;
	retval[0] = c->cr_ngroups;
	return copyout(c->cr_groups, (void *)args[1],
	    c->cr_ngroups * sizeof(gid_t));
}

static int
do_setgroups(SYSARGS)
{
	int n = (int)args[0], err;
	struct ucred *c;

	if ((err = suser(p)) != 0)
		return err;
	if (n < 0 || n > 16)
		return EINVAL;
	c = crdup(p->p_ucred);
	if ((err = copyin((void *)args[1], c->cr_groups, n * sizeof(gid_t)))) {
		crfree(c);
		return err;
	}
	c->cr_ngroups = n;
	proc_setcred(p, c);
	return 0;
}

int
sys_getlogin_r(SYSARGS)
{
	char login[sizeof(((struct session *)0)->s_login)];
	size_t len = (size_t)args[1], n;

	PROCTREE_LOCK();	/* the session may go with a setsid */
	memcpy(login, p->p_p->ps_pgrp->pg_session->s_login, sizeof(login));
	PROCTREE_UNLOCK();
	n = strnlen(login, sizeof(login));
	if (len < n + 1)
		return ERANGE;
	return copyout(login, (void *)args[0], n + 1);
}

int
sys_setlogin(SYSARGS)
{
	char login[sizeof(((struct session *)0)->s_login)];
	int err;

	if ((err = suser(p)) != 0)
		return err;
	memset(login, 0, sizeof(login));
	err = copyinstr((void *)args[0], login, sizeof(login), NULL);
	if (err == ENAMETOOLONG)
		err = EINVAL;
	if (err == 0) {
		PROCTREE_LOCK();
		memcpy(p->p_p->ps_pgrp->pg_session->s_login, login,
		    sizeof(login));
		PROCTREE_UNLOCK();
	}
	return err;
}

/*
 * Credential changes, one at a time: each starts from the process's
 * current credentials (refreshcreds), checks against them and publishes
 * a modified copy, so two threads changing different ids can't undo
 * each other.  The copy may sleep in malloc, hence a rwlock.
 */
static struct rwlock cred_lock = RWLOCK_INITIALIZER("credchg");

/* tools/mksyscalls.py finds sys_* by their definitions: no macro here */
static int
credchg(struct proc *p, int (*fn)(struct proc *, uint64_t *, register_t *),
    uint64_t *args, register_t *retval)
{
	int err;

	rw_enter_write(&cred_lock);
	refreshcreds(p);
	err = fn(p, args, retval);
	rw_exit_write(&cred_lock);
	return err;
}

int
sys_setuid(SYSARGS)
{
	return credchg(p, do_setuid, args, retval);
}

int
sys_seteuid(SYSARGS)
{
	return credchg(p, do_seteuid, args, retval);
}

int
sys_setgid(SYSARGS)
{
	return credchg(p, do_setgid, args, retval);
}

int
sys_setegid(SYSARGS)
{
	return credchg(p, do_setegid, args, retval);
}

int
sys_setresuid(SYSARGS)
{
	return credchg(p, do_setresuid, args, retval);
}

int
sys_setresgid(SYSARGS)
{
	return credchg(p, do_setresgid, args, retval);
}

int
sys_setreuid(SYSARGS)
{
	return credchg(p, do_setreuid, args, retval);
}

int
sys_setregid(SYSARGS)
{
	return credchg(p, do_setregid, args, retval);
}

int
sys_setgroups(SYSARGS)
{
	return credchg(p, do_setgroups, args, retval);
}
