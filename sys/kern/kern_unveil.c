/*
 * unveil(2): the files a process still sees, as in OpenBSD.  Written for
 * unoq's namei(): the rule that counts is the one for the file's name in its
 * directory, else the one for the nearest directory above, found by walking
 * up from where the lookup ended.  So it does not matter how a path got
 * there (relative, "..", symbolic links).
 */
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/vnode.h>
#include <sys/malloc.h>
#include <sys/fcntl.h>
#include <sys/unistd.h>
#include <sys/pledge.h>

#define SYSARGS	struct proc *p, uint64_t *args, register_t *retval
#define UNVEIL_MAX	256		/* rules per process */

struct unveil {
	struct vnode	*uv_dir;	/* referenced */
	char		*uv_name;	/* in it; NULL: the directory itself */
	uint8_t		 uv_flags;	/* UNVEIL_READ, ...; 0: nothing at all */
};

/* ps_unveil, under ps_mtx: UNVEIL_MAX of them, ps_nunveil used */

static struct unveil *
unveil_find(struct process *pr, struct vnode *dir, const char *name)
{
	struct unveil *uv = pr->ps_unveil;

	MUTEX_ASSERT_LOCKED(&pr->ps_mtx);
	for (u_int i = 0; i < pr->ps_nunveil; i++, uv++)
		if (uv->uv_dir == dir && (name == NULL ? uv->uv_name == NULL :
		    uv->uv_name != NULL && strcmp(uv->uv_name, name) == 0))
			return uv;
	return NULL;
}

/* the rule's flags, or -1 */
static int
unveil_flags(struct process *pr, struct vnode *dir, const char *name)
{
	struct unveil *uv;
	int flags;

	mtx_enter(&pr->ps_mtx);
	uv = unveil_find(pr, dir, name);
	flags = uv != NULL ? uv->uv_flags : -1;
	mtx_leave(&pr->ps_mtx);
	return flags;
}

/* namei() found something: may this process know? */
int
unveil_check(struct proc *p, struct nameidata *ndp)
{
	struct process *pr = p->p_p;
	struct vnode *dir, *up;
	int flags = -1, want = ndp->ni_unveil & UNVEIL_MASK;

	if (ndp->ni_vp != NULL && ndp->ni_vp->v_type == VDIR)
		dir = ndp->ni_vp;
	else {
		dir = ndp->ni_dvp;
		flags = unveil_flags(pr, dir, ndp->ni_last);
	}
	if (flags == -1)
		flags = unveil_flags(pr, dir, NULL);
	vref(dir);
	while (flags == -1) {
		if (vn_parent(p, dir, &up) != 0)
			break;			/* removed meanwhile */
		if (up == dir) {
			vrele(up);
			break;
		}
		vrele(dir);
		dir = up;
		flags = unveil_flags(pr, dir, NULL);
	}
	vrele(dir);
	if (flags == -1 || flags == 0)
		return ENOENT;
	return (flags & want) == want ? 0 : EACCES;
}

static void
unveil_free(struct unveil *uv, u_int n)
{
	for (u_int i = 0; i < n; i++) {
		vrele(uv[i].uv_dir);
		if (uv[i].uv_name != NULL)
			free(uv[i].uv_name, M_TEMP, strlen(uv[i].uv_name) + 1);
	}
	free(uv, M_TEMP, UNVEIL_MAX * sizeof(*uv));
}

/* exit, exec, or no promise left that needs paths */
void
unveil_destroy(struct process *pr)
{
	struct unveil *uv;
	u_int n;

	mtx_enter(&pr->ps_mtx);
	uv = pr->ps_unveil;
	n = pr->ps_nunveil;
	pr->ps_unveil = NULL;
	pr->ps_nunveil = 0;
	mtx_leave(&pr->ps_mtx);
	if (uv != NULL)
		unveil_free(uv, n);
}

/* fork: the child sees no more than we do */
void
unveil_copy(struct process *pr, struct process *child)
{
	struct unveil *uv, *from;
	size_t size;
	u_int n = 0;

	child->ps_uvdone = pr->ps_uvdone;
	if (pr->ps_unveil == NULL)
		return;
	uv = malloc(UNVEIL_MAX * sizeof(*uv), M_TEMP, M_WAITOK | M_ZERO);
	for (;;) {
		char *name = NULL;

		/* rules are only ever added: those before n stay */
		mtx_enter(&pr->ps_mtx);
		size = 0;
		if (n < pr->ps_nunveil && pr->ps_unveil[n].uv_name != NULL)
			size = strlen(pr->ps_unveil[n].uv_name) + 1;
		mtx_leave(&pr->ps_mtx);
		if (size > 0)
			name = malloc(size, M_TEMP, M_WAITOK);
		mtx_enter(&pr->ps_mtx);
		if (n >= pr->ps_nunveil) {
			mtx_leave(&pr->ps_mtx);
			if (name != NULL)
				free(name, M_TEMP, size);
			break;
		}
		from = &pr->ps_unveil[n];
		uv[n] = *from;
		uv[n].uv_name = name;
		if (name != NULL)
			memcpy(name, from->uv_name, size);
		vref(from->uv_dir);
		mtx_leave(&pr->ps_mtx);
		n++;
	}
	child->ps_unveil = uv;		/* nobody else knows it yet */
	child->ps_nunveil = n;
}

static int
unveil_add(struct process *pr, struct vnode *dir, const char *name, int flags)
{
	size_t size = name != NULL ? strlen(name) + 1 : 0;
	struct unveil *uv, *fresh;
	char *copy = NULL;
	int err = 0;

	fresh = malloc(UNVEIL_MAX * sizeof(*uv), M_TEMP, M_WAITOK | M_ZERO);
	if (name != NULL) {
		copy = malloc(size, M_TEMP, M_WAITOK);
		memcpy(copy, name, size);
	}
	mtx_enter(&pr->ps_mtx);
	if (pr->ps_uvdone)		/* locked by another thread just now */
		err = EPERM;
	else if ((uv = unveil_find(pr, dir, name)) != NULL)
		uv->uv_flags = (uint8_t)flags;
	else if (pr->ps_nunveil == UNVEIL_MAX)
		err = E2BIG;
	else {
		if (pr->ps_unveil == NULL) {
			pr->ps_unveil = fresh;
			fresh = NULL;
		}
		uv = &pr->ps_unveil[pr->ps_nunveil];
		uv->uv_dir = dir;
		vref(dir);
		uv->uv_name = copy;
		copy = NULL;
		uv->uv_flags = (uint8_t)flags;
		pr->ps_nunveil++;
	}
	mtx_leave(&pr->ps_mtx);
	if (fresh != NULL)
		free(fresh, M_TEMP, UNVEIL_MAX * sizeof(*uv));
	if (copy != NULL)
		free(copy, M_TEMP, size);
	return err;
}

/* does the caller have any access to it?  Then the name is no secret. */
static int
reachable(struct vnode *vp, struct ucred *cr)
{
	return vp != NULL && (vn_access(vp, R_OK, cr) == 0 ||
	    vn_access(vp, W_OK, cr) == 0 || vn_access(vp, X_OK, cr) == 0);
}

int
sys_unveil(SYSARGS)
{
	struct process *pr = p->p_p;
	struct nameidata nd;
	char perm[5], *path;
	int err, flags = 0;

	if (args[0] == 0 && args[1] == 0) {
		mtx_enter(&pr->ps_mtx);
		pr->ps_uvdone = 1;
		mtx_leave(&pr->ps_mtx);
		return 0;
	}
	if (pr->ps_uvdone)
		return EPERM;
	if ((err = copyinstr((void *)args[1], perm, sizeof(perm), NULL)) != 0)
		return err == ENAMETOOLONG ? EINVAL : err;
	for (char *c = perm; *c; c++)
		switch (*c) {
		case 'r': flags |= UNVEIL_READ; break;
		case 'w': flags |= UNVEIL_WRITE; break;
		case 'x': flags |= UNVEIL_EXEC; break;
		case 'c': flags |= UNVEIL_CREATE; break;
		default: return EINVAL;
		}
	path = malloc(MAXPATHLEN, M_TEMP, M_WAITOK);
	if ((err = copyinstr((void *)args[0], path, MAXPATHLEN, NULL)) != 0)
		goto out;
	ndinit(&nd, LOOKUP, FOLLOW | WANTPARENT, p, AT_FDCWD, path);
	nd.ni_unveil = UNVEIL_BYPASS;
	if ((err = namei(&nd)) == ENOENT) {
		/* the last part may be missing: it can be created later */
		ndinit(&nd, CREATE, FOLLOW, p, AT_FDCWD, path);
		nd.ni_unveil = UNVEIL_BYPASS;
		err = namei(&nd);
	}
	if (err)
		goto out;
	if (!reachable(nd.ni_vp, p->p_ucred) &&
	    !reachable(nd.ni_dvp, p->p_ucred))
		err = EPERM;
	else if (nd.ni_vp != NULL && nd.ni_vp->v_type == VDIR)
		err = unveil_add(pr, nd.ni_vp, NULL, flags);
	else
		err = unveil_add(pr, nd.ni_dvp, nd.ni_last, flags);
	nddone(&nd);
out:
	free(path, M_TEMP, MAXPATHLEN);
	return err;
}
