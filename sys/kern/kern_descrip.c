/* Descriptor tables and open-file objects. */
#include <sys/systm.h>
#include <sys/malloc.h>
#include <sys/proc.h>
#include <sys/file.h>
#include <sys/filedesc.h>
#include <sys/resource.h>
#include <machine/cpu.h>

struct filelist filehead = LIST_HEAD_INITIALIZER(filehead);
int numfiles;
int maxfiles = 4096;

struct file *
falloc(void)
{
	struct file *fp = malloc(sizeof(*fp), M_DEVBUF, M_WAITOK | M_ZERO);
	struct proc *p = curproc;

	fp->f_count = 1;
	sigio_init(&fp->f_sigio);
	mtx_init(&fp->f_mtx, IPL_MPFLOOR);
	if (p != NULL && p->p_ucred != NULL) {
		fp->f_cred = p->p_ucred;
		crhold(fp->f_cred);
	}
	LIST_INSERT_HEAD(&filehead, fp, f_list);
	numfiles++;
	return fp;
}

void
fhold(struct file *fp)
{
	fp->f_count++;
}

int
frele(struct file *fp, struct proc *p)
{
	int err = 0;

	if (--fp->f_count > 0)
		return 0;
	if (fp->f_ops && fp->f_ops->fo_close)
		err = fp->f_ops->fo_close(fp, p);
	flock_forget(fp);
	sigio_free(&fp->f_sigio);
	LIST_REMOVE(fp, f_list);
	numfiles--;
	if (fp->f_cred != NULL)
		crfree(fp->f_cred);
	free(fp, M_DEVBUF, sizeof(*fp));
	return err;
}

static void
fd_grow(struct filedesc *fdp, int want)
{
	int n = fdp->fd_nfiles;

	while (n <= want)
		n *= 2;
	struct file **nf = malloc(n * sizeof(*nf), M_DEVBUF, M_WAITOK | M_ZERO);
	char *nfl = malloc(n, M_DEVBUF, M_WAITOK | M_ZERO);
	memcpy(nf, fdp->fd_ofiles, fdp->fd_nfiles * sizeof(*nf));
	memcpy(nfl, fdp->fd_ofileflags, fdp->fd_nfiles);
	free(fdp->fd_ofiles, M_DEVBUF, 0);
	free(fdp->fd_ofileflags, M_DEVBUF, 0);
	fdp->fd_ofiles = nf;
	fdp->fd_ofileflags = nfl;
	fdp->fd_nfiles = n;
}

struct filedesc *
fdinit(void)
{
	struct filedesc *fdp = malloc(sizeof(*fdp), M_DEVBUF, M_WAITOK | M_ZERO);

	fdp->fd_refs = 1;
	fdp->fd_nfiles = NDFILE;
	fdp->fd_ofiles = malloc(NDFILE * sizeof(struct file *), M_DEVBUF,
	    M_WAITOK | M_ZERO);
	fdp->fd_ofileflags = malloc(NDFILE, M_DEVBUF, M_WAITOK | M_ZERO);
	fdp->fd_lastfile = -1;
	LIST_INIT(&fdp->fd_kqlist);
	return fdp;
}

struct filedesc *
fdcopy(struct filedesc *old)
{
	struct filedesc *fdp = fdinit();

	if (old->fd_nfiles > fdp->fd_nfiles)
		fd_grow(fdp, old->fd_nfiles - 1);
	for (int i = 0; i <= old->fd_lastfile; i++) {
		if (old->fd_ofiles[i] &&
		    !(old->fd_ofiles[i]->f_iflags & FIF_LARVAL)) {
			fdp->fd_ofiles[i] = old->fd_ofiles[i];
			fdp->fd_ofileflags[i] = old->fd_ofileflags[i];
			fhold(old->fd_ofiles[i]);
		}
	}
	fdp->fd_lastfile = old->fd_lastfile;
	return fdp;
}

void
fdfree(struct filedesc *fdp, struct proc *p)
{
	if (--fdp->fd_refs > 0)
		return;
	for (int i = 0; i <= fdp->fd_lastfile; i++)
		if (fdp->fd_ofiles[i]) {
			/* knotes on this fd in our kqueues go first */
			if (p != NULL && p->p_p->ps_fd == fdp)
				knote_fdclose(p, i);
			if (p != NULL)
				file_locks_revoke(fdp->fd_ofiles[i], p);
			frele(fdp->fd_ofiles[i], p);
		}
	free(fdp->fd_ofiles, M_DEVBUF, 0);
	free(fdp->fd_ofileflags, M_DEVBUF, 0);
	free(fdp, M_DEVBUF, sizeof(*fdp));
}

struct file *
fd_getfile(struct filedesc *fdp, int fd)
{
	struct file *fp;

	if (fd < 0 || fd >= fdp->fd_nfiles)
		return NULL;
	fp = fdp->fd_ofiles[fd];
	if (fp != NULL && (fp->f_iflags & FIF_LARVAL))
		return NULL;
	return fp;
}

/* OpenBSD's fd_getfile(): the file comes back with a reference */
struct file *
fd_getfile_ref(struct filedesc *fdp, int fd)
{
	struct file *fp = fd_getfile(fdp, fd);

	if (fp != NULL)
		fhold(fp);
	return fp;
}

/*
 * OpenBSD's falloc(): a new file holding two references (the caller's
 * and the table's), its slot reserved but invisible until fdinsert().
 */
int
fd_falloc(struct proc *p, struct file **fpp, int *fdp)
{
	struct file *fp;
	int fd, err;

	if (numfiles >= maxfiles)
		return ENFILE;
	if ((err = fdalloc(p, 0, &fd)) != 0)
		return err;
	fp = falloc();
	fp->f_iflags = FIF_LARVAL;
	fhold(fp);
	p->p_fd->fd_ofiles[fd] = fp;
	p->p_fd->fd_ofileflags[fd] = 0;
	*fpp = fp;
	*fdp = fd;
	return 0;
}

void
fdinsert(struct filedesc *fdp, int fd, int flags, struct file *fp)
{
	KASSERT(fdp->fd_ofiles[fd] == fp);
	fdp->fd_ofileflags[fd] |= flags & (UF_EXCLOSE | UF_FORKCLOSE);
	fp->f_iflags = (fp->f_iflags & ~FIF_LARVAL) | FIF_INSERTED;
}

/* undo fd_falloc: frees the slot only; closef() drops both references */
void
fdremove(struct filedesc *fdp, int fd)
{
	fdp->fd_ofiles[fd] = NULL;
	fdp->fd_ofileflags[fd] = 0;
	while (fdp->fd_lastfile >= 0 && fdp->fd_ofiles[fdp->fd_lastfile] == NULL)
		fdp->fd_lastfile--;
}

/* OpenBSD's closef(): the caller's reference and the table's */
int
closef(struct file *fp, struct proc *p)
{
	if (fp == NULL)
		return 0;
	KASSERT(fp->f_count >= 2);
	fp->f_count--;
	return frele(fp, p);
}

int
fdalloc(struct proc *p, int want, int *result)
{
	struct filedesc *fdp = p->p_fd;
	int lim = (int)MIN(p->p_p->ps_rlimit[RLIMIT_NOFILE].rlim_cur, 4096);

	for (int i = want; i < lim; i++) {
		if (i >= fdp->fd_nfiles)
			fd_grow(fdp, i);
		if (fdp->fd_ofiles[i] == NULL) {
			*result = i;
			if (i > fdp->fd_lastfile)
				fdp->fd_lastfile = i;
			return 0;
		}
	}
	return EMFILE;
}

/* Install fp (caller's reference is transferred) at the lowest free fd. */
int
fd_install(struct proc *p, struct file *fp, int *fdp_out, int flags)
{
	int fd, err = fdalloc(p, 0, &fd);

	if (err)
		return err;
	p->p_fd->fd_ofiles[fd] = fp;
	p->p_fd->fd_ofileflags[fd] = (flags & O_CLOEXEC) ? UF_EXCLOSE : 0;
	*fdp_out = fd;
	return 0;
}

int
fdclose(struct proc *p, int fd)
{
	struct filedesc *fdp = p->p_fd;
	struct file *fp = fd_getfile(fdp, fd);

	if (fp == NULL)
		return EBADF;
	fdp->fd_ofiles[fd] = NULL;
	fdp->fd_ofileflags[fd] = 0;
	knote_fdclose(p, fd);	/* kqueue: drop knotes watching this fd */
	file_locks_revoke(fp, p);	/* POSIX: any close drops the file's locks */
	while (fdp->fd_lastfile >= 0 && fdp->fd_ofiles[fdp->fd_lastfile] == NULL)
		fdp->fd_lastfile--;
	return frele(fp, p);
}

void
fdcloseexec(struct proc *p)
{
	struct filedesc *fdp = p->p_fd;

	for (int i = 0; i <= fdp->fd_lastfile; i++)
		if (fdp->fd_ofiles[i] && (fdp->fd_ofileflags[i] & UF_EXCLOSE))
			fdclose(p, i);
}

/* dup/dup2/dup3/F_DUPFD.  dup2: new is exact; else lowest >= new. */
int
fd_dup(struct proc *p, int old, int new, int flags, int dup2, int *result)
{
	struct filedesc *fdp = p->p_fd;
	struct file *fp = fd_getfile(fdp, old);
	int fd, err;

	if (fp == NULL)
		return EBADF;
	if (dup2) {
		if (new < 0 || new >= (int)MIN(p->p_p->ps_rlimit[RLIMIT_NOFILE].rlim_cur,
		    4096))
			return EBADF;
		if (new == old) {
			*result = new;
			return 0;
		}
		if (new >= fdp->fd_nfiles)
			fd_grow(fdp, new);
		fhold(fp);
		if (fdp->fd_ofiles[new])
			fdclose(p, new);
		fd = new;
		if (fd > fdp->fd_lastfile)
			fdp->fd_lastfile = fd;
	} else {
		if ((err = fdalloc(p, new, &fd)) != 0)
			return err;
		fhold(fp);
	}
	fdp->fd_ofiles[fd] = fp;
	fdp->fd_ofileflags[fd] = (flags & O_CLOEXEC) ? UF_EXCLOSE : 0;
	*result = fd;
	return 0;
}

/* kqueue (kern_event.c): has fd been closed or reused since fp was found? */
int
fd_checkclosed(struct filedesc *fdp, int fd, struct file *fp)
{
	return fd_getfile(fdp, fd) != fp;
}
