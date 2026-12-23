/*
 * A panic's log, kept on disk.  The firmware clears RAM on every reset, so
 * the log has to be on the eMMC before that.
 *
 * rc makes a file of CRASH_SIZE bytes and writes its name to /dev/crash.
 * The kernel keeps the file open and notes where its blocks are; panic()
 * writes the end of the message buffer there with the driver's polled
 * dk_dump, with interrupts off and the other CPUs stopped: no buffer cache,
 * no file system, no locks.  At the next start rc finds the text in the file.
 */
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/fcntl.h>
#include <sys/vnode.h>
#include <sys/rwlock.h>
#include <machine/cpu.h>
#include <sys/disk.h>
#include <sys/disklabel.h>
#include <sys/malloc.h>
#include <sys/msgbuf.h>
#include <sys/crash.h>
#include <sys/uio.h>
#include <sys/rwlock.h>

int	vn_open(struct proc *, int, const char *, int, mode_t, struct vnode **);

#define PIECE		8192		/* no FFS block here is smaller */
#define CRASH_SIZE	(8 * PIECE)

static struct disk	*crash_dk;	/* set last: everything is ready */
static uint64_t		 crash_sec[CRASH_SIZE / PIECE];
static char		 crash_buf[CRASH_SIZE] __aligned(64);
static struct vnode	*crash_vp;
static struct rwlock	 crash_lock = RWLOCK_INITIALIZER("crash");

static int
crash_file(struct proc *p, const char *path)
{
	struct vnode *vp;
	struct vattr va;
	struct disk *dk = NULL;
	int err;

	if ((err = vn_open(p, AT_FDCWD, path, FREAD | FWRITE, 0, &vp)) != 0)
		return err;
	/* no block of the file may still wait to be written */
	if (VOP(vp, fsync) != NULL)
		VOP(vp, fsync)(vp);
	err = EINVAL;
	if (vp->v_type != VREG || vp->v_op->vop_bmap == NULL ||
	    VOP(vp, getattr)(vp, &va) != 0 || va.va_size < CRASH_SIZE)
		goto bad;
	for (int i = 0; i < CRASH_SIZE / PIECE; i++) {
		dev_t dev;
		daddr_t blk;
		size_t contig;
		int part;

		if ((err = VOP(vp, bmap)(vp, (off_t)i * PIECE, &dev, &blk,
		    &contig)) != 0)
			goto bad;
		dk = disk_lookup(dev, &part);
		if (blk <= 0 || contig < PIECE || dk == NULL ||
		    dk->dk_dump == NULL || dk->dk_readonly ||
		    part >= MAXPARTITIONS) {
			err = EOPNOTSUPP;
			goto bad;
		}
		crash_sec[i] = blk +
		    DL_GETPOFFSET(&dk->dk_label.d_partitions[part]);
	}
	crash_vp = vp;		/* our reference keeps the blocks allocated */
	__atomic_store_n(&crash_dk, dk, __ATOMIC_RELEASE);
	return 0;
bad:
	vrele(vp);
	return err;
}

/* write(2) on /dev/crash: a path, or "panic" to try it out */
int
crash_write(struct uio *uio)
{
	size_t n = uio->uio_resid;
	char *path;
	int err;

	if ((err = suser(curproc)) != 0)
		return err;
	if (n == 0 || n >= MAXPATHLEN)
		return EINVAL;
	path = malloc(MAXPATHLEN, M_TEMP, M_WAITOK | M_ZERO);
	if ((err = uiomove(path, n, uio)) == 0) {
		if (path[n - 1] == '\n')
			path[n - 1] = 0;
		if (strcmp(path, "panic") == 0)
			panic("asked for on /dev/crash");
		rw_enter_write(&crash_lock);
		err = crash_vp != NULL ? EBUSY : crash_file(curproc, path);
		rw_exit_write(&crash_lock);
	}
	free(path, M_TEMP, MAXPATHLEN);
	return err;
}

/* panic(): interrupts are off and nobody else runs */
void
crash_dump(void)
{
	struct disk *dk = crash_dk;
	size_t len = msgbuf_len(), n = MIN(len, CRASH_SIZE);

	if (dk == NULL)
		return;
	crash_dk = NULL;	/* once, also if the driver panics */
	memset(crash_buf, 0, sizeof(crash_buf));
	msgbuf_read(crash_buf, len - n, n);
	for (int i = 0; i < CRASH_SIZE / PIECE; i++)
		if (dk->dk_dump(dk, crash_sec[i], crash_buf + i * PIECE,
		    PIECE / 512) != 0) {
			printf("crash: cannot write the log\n");
			return;
		}
	if (dk->dk_dump(dk, 0, NULL, 0) == 0)
		printf("crash: log written\n");
}
