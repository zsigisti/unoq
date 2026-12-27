/*
 * Descriptor tables and open-file objects.
 *
 * Locking, as in OpenBSD:
 *  - f_count is atomic; the last frele() closes the file (it may sleep,
 *    so nobody calls it with a mutex held).
 *  - filedesc fd_lock (fdplock, a sleeping rwlock taken for writing)
 *    serialises changes to a table: allocation, install, close, dup,
 *    growth.  Code that allocates a slot and fills it later holds it
 *    across both.
 *  - filedesc fd_fplock (a spin mutex) covers the slot arrays for
 *    lookups: fd_getfile() takes it, so it never needs fdplock.  Writers
 *    take it too (inside fdplock) whenever they change a slot.
 *  - filelist_mtx: filehead and numfiles.
 * fd_getfile() returns the file with a reference the caller drops with
 * FRELE(): another thread may close the descriptor meanwhile.
 */
#include <sys/systm.h>
#include <sys/malloc.h>
#include <sys/proc.h>
#include <sys/file.h>
#include <sys/vnode.h>
#include <sys/filedesc.h>
#include <sys/resource.h>
#include <machine/cpu.h>

struct filelist filehead = LIST_HEAD_INITIALIZER(filehead);
struct mutex filelist_mtx = MUTEX_INITIALIZER_FLAGS(IPL_HIGH, "filelist", 0);
int numfiles;
int maxfiles = 4096;

void	knote_fdclose(struct proc *, int);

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
	mtx_enter(&filelist_mtx);
	LIST_INSERT_HEAD(&filehead, fp, f_list);
	numfiles++;
	mtx_leave(&filelist_mtx);
	return fp;
}

void
fhold(struct file *fp)
{
	__atomic_add_fetch(&fp->f_count, 1, __ATOMIC_RELAXED);
}

/*
 * A reference to a file found on filehead (filelist_mtx held), unless
 * its last one is already gone and it is on its way out.
 */
int
fhold_live(struct file *fp)
{
	int c = __atomic_load_n(&fp->f_count, __ATOMIC_RELAXED);

	MUTEX_ASSERT_LOCKED(&filelist_mtx);
	while (c > 0)
		if (__atomic_compare_exchange_n(&fp->f_count, &c, c + 1, 0,
		    __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
			return 1;
	return 0;
}

int
frele(struct file *fp, struct proc *p)
{
	int err = 0;

	if (__atomic_sub_fetch(&fp->f_count, 1, __ATOMIC_ACQ_REL) > 0)
		return 0;
	if (fp->f_ops && fp->f_ops->fo_close)
		err = fp->f_ops->fo_close(fp, p);
	flock_forget(fp);
	sigio_free(&fp->f_sigio);
	mtx_enter(&filelist_mtx);
	LIST_REMOVE(fp, f_list);
	numfiles--;
	mtx_leave(&filelist_mtx);
	if (fp->f_cred != NULL)
		crfree(fp->f_cred);
	free(fp, M_DEVBUF, sizeof(*fp));
	return err;
}

/* f_flag bits clr off, set on (fcntl F_SETFL, FIONBIO) */
void
file_setflags(struct file *fp, u_int clr, u_int set)
{
	mtx_enter(&fp->f_mtx);
	fp->f_flag = (fp->f_flag & ~clr) | set;
	mtx_leave(&fp->f_mtx);
}

int
foffset_locks(struct file *fp)
{
	struct vnode *vp = fp->f_data;

	return fp->f_type == DTYPE_VNODE &&
	    (vp->v_type == VREG || vp->v_type == VDIR);
}

/*
 * f_offbusy: 0 free, 1 taken, 2 taken and somebody sleeps.  A sleeper looks
 * again under sched_lock, which wakeup() takes: none is missed.
 */
static int
foffset_moved(const void *busy)
{
	return __atomic_load_n((const int *)busy, __ATOMIC_RELAXED) != 2;
}

off_t
foffset_lock(struct file *fp)
{
	int is = 0;

	if (!__atomic_compare_exchange_n(&fp->f_offbusy, &is, 1, 0,
	    __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
		while (__atomic_exchange_n(&fp->f_offbusy, 2,
		    __ATOMIC_ACQUIRE) != 0)
			tsleep_unless(&fp->f_offbusy, 0, "foffset", 0,
			    foffset_moved, &fp->f_offbusy);
	return fp->f_offset;
}

void
foffset_unlock(struct file *fp, off_t off)
{
	fp->f_offset = off;
	if (__atomic_exchange_n(&fp->f_offbusy, 0, __ATOMIC_RELEASE) == 2)
		wakeup(&fp->f_offbusy);
}

/* slots up to want at least; fdplock held (the allocation may sleep) */
static void
fd_grow(struct filedesc *fdp, int want)
{
	int n = fdp->fd_nfiles;
	struct file **of;
	char *ofl;

	fdpassertlocked(fdp);
	if (want < n)
		return;
	while (n <= want)
		n *= 2;
	struct file **nf = malloc(n * sizeof(*nf), M_DEVBUF, M_WAITOK | M_ZERO);
	char *nfl = malloc(n, M_DEVBUF, M_WAITOK | M_ZERO);
	mtx_enter(&fdp->fd_fplock);
	memcpy(nf, fdp->fd_ofiles, fdp->fd_nfiles * sizeof(*nf));
	memcpy(nfl, fdp->fd_ofileflags, fdp->fd_nfiles);
	of = fdp->fd_ofiles;
	ofl = fdp->fd_ofileflags;
	fdp->fd_ofiles = nf;
	fdp->fd_ofileflags = nfl;
	fdp->fd_nfiles = n;
	mtx_leave(&fdp->fd_fplock);
	free(of, M_DEVBUF, 0);
	free(ofl, M_DEVBUF, 0);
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
	rw_init(&fdp->fd_lock, "fdlock");
	mtx_init(&fdp->fd_fplock, IPL_MPFLOOR);
	LIST_INIT(&fdp->fd_kqlist);
	return fdp;
}

struct filedesc *
fdcopy(struct filedesc *old)
{
	struct filedesc *fdp = fdinit();

	fdplock(old);
	fdplock(fdp);
	if (old->fd_nfiles > fdp->fd_nfiles)
		fd_grow(fdp, old->fd_nfiles - 1);
	for (int i = 0; i <= old->fd_lastfile; i++) {
		/*
		 * A kqueue stays behind: its knotes and kq_fdp belong to the
		 * old table, which may be gone before the child closes it.
		 */
		if (old->fd_ofiles[i] &&
		    old->fd_ofiles[i]->f_type != DTYPE_KQUEUE &&
		    !(old->fd_ofiles[i]->f_iflags & FIF_LARVAL)) {
			fdp->fd_ofiles[i] = old->fd_ofiles[i];
			fdp->fd_ofileflags[i] = old->fd_ofileflags[i];
			fhold(old->fd_ofiles[i]);
		}
	}
	fdp->fd_lastfile = old->fd_lastfile;
	fdpunlock(fdp);
	fdpunlock(old);
	return fdp;
}

/* a reference to a table another process owns (sysctl KERN_FILE) */
void
fdhold(struct filedesc *fdp)
{
	__atomic_add_fetch(&fdp->fd_refs, 1, __ATOMIC_RELAXED);
}

void
fdrele(struct filedesc *fdp)
{
	if (__atomic_sub_fetch(&fdp->fd_refs, 1, __ATOMIC_ACQ_REL) > 0)
		return;
	KASSERT(fdp->fd_lastfile < 0);	/* fdfree closed everything */
	free(fdp->fd_ofiles, M_DEVBUF, 0);
	free(fdp->fd_ofileflags, M_DEVBUF, 0);
	free(fdp, M_DEVBUF, sizeof(*fdp));
}

/*
 * Exit: close every file as the owner p (its POSIX locks and knotes go
 * too).  The caller then unlinks the table and drops the owner's
 * reference (fdrele); a sysctl walking it meanwhile sees it emptied.
 */
void
fdfree(struct filedesc *fdp, struct proc *p)
{
	/*
	 * Under fdplock, as knote_fdclose() wants; a kqueue's last close
	 * (KQRELE) sees we hold it and does not take it again.
	 */
	fdplock(fdp);
	for (int i = 0; i <= fdp->fd_lastfile; i++) {
		struct file *fp = fdp->fd_ofiles[i];

		if (fp == NULL)
			continue;
		mtx_enter(&fdp->fd_fplock);
		fdp->fd_ofiles[i] = NULL;
		mtx_leave(&fdp->fd_fplock);
		/* knotes on this fd in our kqueues go first */
		if (p != NULL && p->p_p->ps_fd == fdp)
			knote_fdclose(p, i);
		if (p != NULL)
			file_locks_revoke(fp, p);
		frele(fp, p);
	}
	mtx_enter(&fdp->fd_fplock);
	fdp->fd_lastfile = -1;
	mtx_leave(&fdp->fd_fplock);
	fdpunlock(fdp);
}

/* OpenBSD's fd_getfile(): the file comes back with a reference */
struct file *
fd_getfile(struct filedesc *fdp, int fd)
{
	struct file *fp = NULL;

	if (fd < 0)
		return NULL;
	mtx_enter(&fdp->fd_fplock);
	if (fd < fdp->fd_nfiles) {
		fp = fdp->fd_ofiles[fd];
		if (fp != NULL && (fp->f_iflags & FIF_LARVAL))
			fp = NULL;
		if (fp != NULL)
			fhold(fp);
	}
	mtx_leave(&fdp->fd_fplock);
	return fp;
}

/* the UF_* flags of fd, or -1 if it is not open */
int
fd_getflags(struct filedesc *fdp, int fd)
{
	int fl = -1;

	if (fd < 0)
		return -1;
	mtx_enter(&fdp->fd_fplock);
	if (fd < fdp->fd_nfiles && fdp->fd_ofiles[fd] != NULL)
		fl = (u_char)fdp->fd_ofileflags[fd];
	mtx_leave(&fdp->fd_fplock);
	return fl;
}

/* UF_* bits clr off, set on; EBADF if fd is not open */
int
fd_setflags(struct filedesc *fdp, int fd, int clr, int set)
{
	int err = EBADF;

	if (fd < 0)
		return EBADF;
	mtx_enter(&fdp->fd_fplock);
	if (fd < fdp->fd_nfiles && fdp->fd_ofiles[fd] != NULL) {
		fdp->fd_ofileflags[fd] = (fdp->fd_ofileflags[fd] & ~clr) | set;
		err = 0;
	}
	mtx_leave(&fdp->fd_fplock);
	return err;
}

/* open descriptors (getdtablecount) */
int
fd_count(struct filedesc *fdp)
{
	int n = 0;

	mtx_enter(&fdp->fd_fplock);
	for (int i = 0; i <= fdp->fd_lastfile; i++)
		n += fdp->fd_ofiles[i] != NULL;
	mtx_leave(&fdp->fd_fplock);
	return n;
}

/* the slot's file without a reference; fdplock or fd_fplock held */
struct file *
fd_slot(struct filedesc *fdp, int fd)
{
	return (fd >= 0 && fd < fdp->fd_nfiles) ? fdp->fd_ofiles[fd] : NULL;
}

/* set a slot (fdplock held) */
void
fd_setslot(struct filedesc *fdp, int fd, struct file *fp, int flags)
{
	fdpassertlocked(fdp);
	mtx_enter(&fdp->fd_fplock);
	fdp->fd_ofiles[fd] = fp;
	fdp->fd_ofileflags[fd] = flags;
	if (fp != NULL && fd > fdp->fd_lastfile)
		fdp->fd_lastfile = fd;
	while (fdp->fd_lastfile >= 0 && fdp->fd_ofiles[fdp->fd_lastfile] == NULL)
		fdp->fd_lastfile--;
	mtx_leave(&fdp->fd_fplock);
}

/*
 * OpenBSD's falloc(): a new file holding two references (the caller's
 * and the table's), its slot reserved but invisible until fdinsert().
 * fdplock held.
 */
int
fd_falloc(struct proc *p, struct file **fpp, int *fdp)
{
	struct file *fp;
	int fd, err;

	fdpassertlocked(p->p_fd);
	if (numfiles >= maxfiles)
		return ENFILE;
	if ((err = fdalloc(p, 0, &fd)) != 0)
		return err;
	fp = falloc();
	fp->f_iflags = FIF_LARVAL;
	fhold(fp);
	fd_setslot(p->p_fd, fd, fp, 0);
	*fpp = fp;
	*fdp = fd;
	return 0;
}

/*
 * fd(4): an open of /dev/fd/<old> is a dup of old into the slot the open
 * reserved, if old allows what is asked for.  As in OpenBSD, not for
 * set-id programs, whose caller chose the file name.
 */
int
fd_dupopen(struct proc *p, int fd, int old, int fflags, int flags)
{
	struct filedesc *fdp = p->p_fd;
	struct file *fp;
	int err = 0;

	fdplock(fdp);
	fp = fd_slot(fdp, old);
	if (p->p_p->ps_flags & PS_SUGID)
		err = EPERM;
	else if (fp == NULL || (fp->f_iflags & FIF_LARVAL))
		err = EBADF;
	else if ((fflags & (FREAD | FWRITE)) & ~fp->f_flag)
		err = EACCES;
	if (err == 0) {
		fhold(fp);
		fd_setslot(fdp, fd, fp, flags);
	} else
		fdremove(fdp, fd);
	fdpunlock(fdp);
	return err;
}

/* fdplock held */
void
fdinsert(struct filedesc *fdp, int fd, int flags, struct file *fp)
{
	fdpassertlocked(fdp);
	KASSERT(fdp->fd_ofiles[fd] == fp);
	mtx_enter(&fdp->fd_fplock);
	fdp->fd_ofileflags[fd] |= flags & (UF_EXCLOSE | UF_FORKCLOSE);
	fp->f_iflags = (fp->f_iflags & ~FIF_LARVAL) | FIF_INSERTED;
	mtx_leave(&fdp->fd_fplock);
}

/* undo fd_falloc: frees the slot only; closef() drops both references */
void
fdremove(struct filedesc *fdp, int fd)
{
	fd_setslot(fdp, fd, NULL, 0);
}

/* OpenBSD's closef(): the caller's reference and the table's */
int
closef(struct file *fp, struct proc *p)
{
	if (fp == NULL)
		return 0;
	KASSERT(fp->f_count >= 2);
	__atomic_sub_fetch(&fp->f_count, 1, __ATOMIC_RELAXED);
	return frele(fp, p);
}

/*
 * The lowest free slot >= want; fdplock held, and the caller fills it
 * before letting go of the lock.
 */
int
fdalloc(struct proc *p, int want, int *result)
{
	struct filedesc *fdp = p->p_fd;
	int lim = (int)MIN(p->p_p->ps_rlimit[RLIMIT_NOFILE].rlim_cur, 4096);

	fdpassertlocked(fdp);
	for (int i = want; i < lim; i++) {
		if (i >= fdp->fd_nfiles)
			fd_grow(fdp, i);
		if (fdp->fd_ofiles[i] == NULL) {
			*result = i;
			return 0;
		}
	}
	return EMFILE;
}

/* Install fp (caller's reference is transferred) at the lowest free fd. */
int
fd_install(struct proc *p, struct file *fp, int *fdp_out, int flags)
{
	struct filedesc *fdp = p->p_fd;
	int fd, err;

	fdplock(fdp);
	if ((err = fdalloc(p, 0, &fd)) == 0) {
		fd_setslot(fdp, fd, fp, (flags & O_CLOEXEC) ? UF_EXCLOSE : 0);
		*fdp_out = fd;
	}
	fdpunlock(fdp);
	return err;
}

/*
 * Take fd out of the table (fdplock held): knotes and POSIX locks on it
 * go too.  Returns the file, whose table reference the caller drops
 * (after fdpunlock: the close may want the lock), or NULL.
 */
static struct file *
fd_unlink(struct proc *p, int fd)
{
	struct filedesc *fdp = p->p_fd;
	struct file *fp = fd_slot(fdp, fd);

	fdpassertlocked(fdp);
	if (fp == NULL || (fp->f_iflags & FIF_LARVAL))
		return NULL;
	fd_setslot(fdp, fd, NULL, 0);
	knote_fdclose(p, fd);	/* kqueue: drop knotes watching this fd */
	file_locks_revoke(fp, p);	/* POSIX: any close drops the file's locks */
	return fp;
}

int
fdclose(struct proc *p, int fd)
{
	struct filedesc *fdp = p->p_fd;
	struct file *fp;

	fdplock(fdp);
	fp = fd_unlink(p, fd);
	fdpunlock(fdp);
	if (fp == NULL)
		return EBADF;
	return frele(fp, p);
}

/* every descriptor >= fd (closefrom) */
void
fdcloseabove(struct proc *p, int fd)
{
	struct filedesc *fdp = p->p_fd;
	struct file *fp;

	for (;;) {
		fdplock(fdp);
		/* from the top down: fd_lastfile only ever shrinks */
		if (fdp->fd_lastfile < fd) {
			fdpunlock(fdp);
			return;
		}
		fp = fd_unlink(p, fdp->fd_lastfile);
		if (fp == NULL)		/* larval: leave it to its owner */
			fd = fdp->fd_lastfile + 1;
		fdpunlock(fdp);
		if (fp != NULL)
			frele(fp, p);
	}
}

void
fdcloseexec(struct proc *p)
{
	struct filedesc *fdp = p->p_fd;
	struct file *fp;

	for (int i = 0;; i++) {
		fdplock(fdp);
		if (i > fdp->fd_lastfile) {
			fdpunlock(fdp);
			return;
		}
		fp = NULL;
		if (fdp->fd_ofiles[i] && (fdp->fd_ofileflags[i] & UF_EXCLOSE))
			fp = fd_unlink(p, i);
		fdpunlock(fdp);
		if (fp != NULL)
			frele(fp, p);
	}
}

/* dup/dup2/dup3/F_DUPFD.  dup2: new is exact; else lowest >= new. */
int
fd_dup(struct proc *p, int old, int new, int flags, int dup2, int *result)
{
	struct filedesc *fdp = p->p_fd;
	struct file *fp, *closing = NULL;
	int fd, err;

	if (dup2 && (new < 0 || new >= (int)MIN(
	    p->p_p->ps_rlimit[RLIMIT_NOFILE].rlim_cur, 4096)))
		return EBADF;
	fdplock(fdp);
	fp = fd_slot(fdp, old);
	if (fp == NULL || (fp->f_iflags & FIF_LARVAL)) {
		fdpunlock(fdp);
		return EBADF;
	}
	if (dup2) {
		if (new == old) {
			fdpunlock(fdp);
			*result = new;
			return 0;
		}
		fd_grow(fdp, new);
		if (fdp->fd_ofiles[new] != NULL &&
		    (fdp->fd_ofiles[new]->f_iflags & FIF_LARVAL)) {
			fdpunlock(fdp);
			return EBUSY;	/* being opened by another thread */
		}
		closing = fd_unlink(p, new);
		fd = new;
	} else if ((err = fdalloc(p, new, &fd)) != 0) {
		fdpunlock(fdp);
		return err;
	}
	fhold(fp);
	fd_setslot(fdp, fd, fp, (flags & O_CLOEXEC) ? UF_EXCLOSE : 0);
	fdpunlock(fdp);
	if (closing != NULL)
		frele(closing, p);
	*result = fd;
	return 0;
}

/* kqueue (kern_event.c): has fd been closed or reused since fp was found? */
int
fd_checkclosed(struct filedesc *fdp, int fd, struct file *fp)
{
	int closed;

	mtx_enter(&fdp->fd_fplock);
	closed = fd_slot(fdp, fd) != fp;
	mtx_leave(&fdp->fd_fplock);
	return closed;
}
