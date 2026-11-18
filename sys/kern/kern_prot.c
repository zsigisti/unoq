/* Process identity: ids, groups, sessions. */
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/tty.h>
#include <machine/cpu.h>

#define SYSARGS	struct proc *p, uint64_t *args, register_t *retval

int sys_getpid(SYSARGS) { retval[0] = p->p_p->ps_pid; return 0; }
int sys_getppid(SYSARGS) { retval[0] = p->p_p->ps_pptr ? p->p_p->ps_pptr->ps_pid : 0; return 0; }
int sys_getuid(SYSARGS) { retval[0] = p->p_ucred->cr_ruid; return 0; }
int sys_geteuid(SYSARGS) { retval[0] = p->p_ucred->cr_uid; return 0; }
int sys_getgid(SYSARGS) { retval[0] = p->p_ucred->cr_rgid; return 0; }
int sys_getegid(SYSARGS) { retval[0] = p->p_ucred->cr_gid; return 0; }
int sys_getthrid(SYSARGS) { retval[0] = p->p_tid; return 0; }
int sys_issetugid(SYSARGS) { retval[0] = (p->p_p->ps_flags & PS_SUGID) != 0; return 0; }
int sys_getpgrp(SYSARGS) { retval[0] = p->p_p->ps_pgrp->pg_id; return 0; }

int
sys_getpgid(SYSARGS)
{
	struct process *t = args[0] ? prfind((pid_t)args[0]) : p->p_p;
	if (t == NULL)
		return ESRCH;
	retval[0] = t->ps_pgrp->pg_id;
	return 0;
}

int
sys_getsid(SYSARGS)
{
	struct process *t = args[0] ? prfind((pid_t)args[0]) : p->p_p;
	if (t == NULL)
		return ESRCH;
	retval[0] = t->ps_pgrp->pg_session->s_sid;
	return 0;
}

int
sys_setsid(SYSARGS)
{
	if (p->p_p->ps_pgrp->pg_id == p->p_p->ps_pid || pgfind(p->p_p->ps_pid))
		return EPERM;
	enterpgrp(p->p_p, p->p_p->ps_pid, 1);
	retval[0] = p->p_p->ps_pid;
	return 0;
}

int
sys_setpgid(SYSARGS)
{
	pid_t pid = (pid_t)args[0], pgid = (pid_t)args[1];
	struct process *pr = p->p_p, *t;
	struct pgrp *pg;

	if (pgid < 0)
		return EINVAL;
	if (pid == 0 || pid == pr->ps_pid)
		t = pr;
	else {
		t = prfind(pid);
		if (t == NULL || t->ps_pptr != pr)
			return ESRCH;
		if (t->ps_pgrp->pg_session != pr->ps_pgrp->pg_session)
			return EPERM;
		if (t->ps_flags & PS_EXEC)
			return EACCES;
	}
	if (t->ps_pgrp->pg_session->s_leader == t)
		return EPERM;
	if (pgid == 0)
		pgid = t->ps_pid;
	if (pgid != t->ps_pid) {
		pg = pgfind(pgid);
		if (pg == NULL || pg->pg_session != pr->ps_pgrp->pg_session)
			return EPERM;
	}
	return enterpgrp(t, pgid, 0);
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

int
sys_setuid(SYSARGS)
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

int
sys_seteuid(SYSARGS)
{
	uid_t uid = (uid_t)args[0];
	struct ucred *c = p->p_ucred;

	if (uid != c->cr_ruid && uid != c->cr_svuid && suser(p))
		return EPERM;
	return setcred(p, f_seteuid, args);
}

int
sys_setgid(SYSARGS)
{
	gid_t gid = (gid_t)args[0];
	struct ucred *c = p->p_ucred;

	if (gid != c->cr_rgid && gid != c->cr_svgid && suser(p))
		return EPERM;
	if (c->cr_uid != 0)
		return setcred(p, f_setegid, args);
	return setcred(p, f_setgid, args);
}

int
sys_setegid(SYSARGS)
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

int
sys_setresuid(SYSARGS)
{
	struct ucred *c = p->p_ucred;

	for (int i = 0; i < 3; i++)
		if (!id_allowed((uid_t)args[i], c->cr_ruid, c->cr_uid,
		    c->cr_svuid) && suser(p))
			return EPERM;
	return setcred(p, f_setresuid, args);
}

int
sys_setresgid(SYSARGS)
{
	struct ucred *c = p->p_ucred;

	for (int i = 0; i < 3; i++)
		if (!id_allowed((gid_t)args[i], c->cr_rgid, c->cr_gid,
		    c->cr_svgid) && suser(p))
			return EPERM;
	return setcred(p, f_setresgid, args);
}

int
sys_setreuid(SYSARGS)
{
	uint64_t a[3] = { args[0], args[1], (uint64_t)-1 };
	return sys_setresuid(p, a, retval);
}

int
sys_setregid(SYSARGS)
{
	uint64_t a[3] = { args[0], args[1], (uint64_t)-1 };
	return sys_setresgid(p, a, retval);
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

int
sys_setgroups(SYSARGS)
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
	struct session *s = p->p_p->ps_pgrp->pg_session;
	size_t len = (size_t)args[1], n = strnlen(s->s_login,
	    sizeof(s->s_login));

	if (len < n + 1)
		return ERANGE;
	return copyout(s->s_login, (void *)args[0], n + 1);
}

int
sys_setlogin(SYSARGS)
{
	struct session *s = p->p_p->ps_pgrp->pg_session;
	int err;

	if ((err = suser(p)) != 0)
		return err;
	err = copyinstr((void *)args[0], s->s_login, sizeof(s->s_login), NULL);
	if (err == ENAMETOOLONG)
		err = EINVAL;
	return err;
}
