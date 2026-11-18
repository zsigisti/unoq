/* Descriptor tables and open-file objects. */
#include <sys/systm.h>
#include <sys/malloc.h>
#include <sys/proc.h>
#include <sys/file.h>
#include <sys/filedesc.h>
#include <sys/resource.h>

struct file *
falloc(void)
{
	struct file *fp = malloc(sizeof(*fp), M_DEVBUF, M_WAITOK | M_ZERO);
	fp->f_count = 1;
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
	return fdp;
}

struct filedesc *
fdcopy(struct filedesc *old)
{
	struct filedesc *fdp = fdinit();

	if (old->fd_nfiles > fdp->fd_nfiles)
		fd_grow(fdp, old->fd_nfiles - 1);
	for (int i = 0; i <= old->fd_lastfile; i++) {
		if (old->fd_ofiles[i]) {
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
		if (fdp->fd_ofiles[i])
			frele(fdp->fd_ofiles[i], p);
	free(fdp->fd_ofiles, M_DEVBUF, 0);
	free(fdp->fd_ofileflags, M_DEVBUF, 0);
	free(fdp, M_DEVBUF, sizeof(*fdp));
}

struct file *
fd_getfile(struct filedesc *fdp, int fd)
{
	if (fd < 0 || fd >= fdp->fd_nfiles)
		return NULL;
	return fdp->fd_ofiles[fd];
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
