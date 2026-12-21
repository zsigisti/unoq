/*
 * Vnodes: a small BSD-style VFS.  The giant lock serialises the kernel,
 * so vnodes carry a reference count but no lock.
 */
#ifndef _SYS_VNODE_H_
#define _SYS_VNODE_H_
#include <sys/param.h>
#include <sys/queue.h>
#include <sys/time.h>
#include <sys/stat.h>
#include <sys/event.h>

struct uio;
struct proc;
struct ucred;
struct mount;
struct vnode;
struct dirent;
struct process;
struct posixlock;
LIST_HEAD(posixlock_head, posixlock);

enum vtype { VNON, VREG, VDIR, VBLK, VCHR, VLNK, VSOCK, VFIFO, VBAD };

struct vattr {
	enum vtype	va_type;
	mode_t		va_mode;	/* permission bits only */
	nlink_t		va_nlink;
	uid_t		va_uid;
	gid_t		va_gid;
	dev_t		va_fsid;
	ino_t		va_fileid;
	off_t		va_size;
	long		va_blocksize;
	struct timespec	va_atime, va_mtime, va_ctime;
	dev_t		va_rdev;
	off_t		va_bytes;
	u_int		va_flags;
	int		va_vaflags;
};
#define VNOVAL		(-1)
#define VA_UTIMES_NULL	0x01

struct componentname {
	const char	*cn_nameptr;	/* not NUL-terminated */
	size_t		 cn_namelen;
};

struct vops {
	int (*vop_lookup)(struct vnode *dvp, struct componentname *,
	    struct vnode **vpp);
	int (*vop_create)(struct vnode *dvp, struct componentname *,
	    struct vattr *, struct vnode **vpp);	/* also mknod/mkdir */
	int (*vop_remove)(struct vnode *dvp, struct componentname *,
	    struct vnode *vp);
	int (*vop_rmdir)(struct vnode *dvp, struct componentname *,
	    struct vnode *vp);
	int (*vop_link)(struct vnode *dvp, struct componentname *,
	    struct vnode *vp);
	int (*vop_rename)(struct vnode *fdvp, struct componentname *fcn,
	    struct vnode *fvp, struct vnode *tdvp, struct componentname *tcn,
	    struct vnode *tvp);
	int (*vop_symlink)(struct vnode *dvp, struct componentname *,
	    struct vattr *, const char *target, struct vnode **vpp);
	int (*vop_readlink)(struct vnode *, struct uio *);
	int (*vop_read)(struct vnode *, struct uio *, int ioflag);
	int (*vop_write)(struct vnode *, struct uio *, int ioflag);
	int (*vop_getattr)(struct vnode *, struct vattr *);
	int (*vop_setattr)(struct vnode *, struct vattr *);
	int (*vop_readdir)(struct vnode *, struct uio *, int *eofp);
	int (*vop_open)(struct vnode *, int mode, struct proc *);
	int (*vop_close)(struct vnode *, int fflag, struct proc *);
	int (*vop_ioctl)(struct vnode *, u_long cmd, void *data, int fflag,
	    struct proc *);
	int (*vop_poll)(struct vnode *, int events, struct proc *);
	int (*vop_fsync)(struct vnode *);
	void (*vop_inactive)(struct vnode *);	/* last reference dropped */
	/*
	 * Optional: the device and DEV_BSIZE block holding byte off of a
	 * regular file, and how many bytes from there are contiguous on
	 * disk.  ENXIO for a hole.  Swap files use it to do page I/O
	 * straight to the disk, past the buffer cache.
	 */
	int (*vop_bmap)(struct vnode *, off_t off, dev_t *devp,
	    daddr_t *blknop, size_t *contigp);
};

struct vnode {
	enum vtype	 v_type;
	int		 v_usecount;
	int		 v_writecount;
	int		 v_textcount;	/* executable mappings (ETXTBSY) */
	const struct vops *v_op;
	void		*v_data;
	struct mount	*v_mount;	/* fs this vnode lives on */
	struct mount	*v_mountedhere;	/* mount point covering it */
	dev_t		 v_rdev;	/* VCHR/VBLK */
	int		 v_flag;
	TAILQ_ENTRY(vnode) v_list;
	void		*v_fifoinfo;	/* wave1-ipc: VFIFO buffer while open */
	struct socket	*v_socket;	/* wave1-net: bound AF_UNIX socket */
	struct klist	 v_klist;	/* kqueue: EVFILT_VNODE, FIFO filters */
	struct posixlock_head v_advlocks;	/* fcntl(2) POSIX record locks */
};
/* kqueue: report a change to EVFILT_VNODE watchers (NOTE_* hint) */
#define VN_KNOTE(vp, hint)	knote(&(vp)->v_klist, (hint))
#define VROOT		0x01		/* root of its file system */

struct mount {
	TAILQ_ENTRY(mount) mnt_list;
	struct vnode	*mnt_vnodecovered;
	struct vnode	*mnt_root;
	const char	*mnt_type;
	char		 mnt_from[64];
	char		 mnt_on[MAXPATHLEN];
	void		*mnt_data;
	dev_t		 mnt_dev;
	int		 mnt_flag;
	int		 (*mnt_statfs)(struct mount *, void *);
	int		 (*mnt_sync)(struct mount *);
	int		 (*mnt_unmount)(struct mount *);
	int		 (*mnt_shutdown)(struct mount *);	/* reboot: leave clean */
};
extern TAILQ_HEAD(mntlist, mount) mountlist;

/* ioflag */
#define IO_APPEND	0x01
#define IO_NDELAY	0x02
#define IO_SYNC		0x04

/* vfs_subr.c */
struct vnode	*vnalloc(enum vtype, const struct vops *, void *, struct mount *);
void		 vref(struct vnode *);
void		 vrele(struct vnode *);
int		 vn_stat(struct vnode *, struct stat *);
int		 vn_access(struct vnode *, int mode, struct ucred *);
int		 vn_rdwr(int rw, struct vnode *, void *base, size_t len,
		    off_t off, size_t *resid);
mode_t		 vttoif(enum vtype);
void		 vfs_timestamp(struct timespec *);
extern struct vnode *rootvnode;
int		 vfs_mount(struct vnode *covered, struct mount *);

/* vfs_lookup.c */
struct nameidata {
	const char	*ni_dirp;	/* path (kernel space) */
	int		 ni_dirfd;	/* AT_FDCWD or fd */
	int		 ni_op;		/* LOOKUP, CREATE, DELETE, RENAME */
	int		 ni_flags;	/* FOLLOW, LOCKPARENT, ... */
	struct proc	*ni_proc;
	struct vnode	*ni_dvp;	/* parent (if WANTPARENT) */
	struct vnode	*ni_vp;		/* result, may be NULL on CREATE */
	struct componentname ni_cnd;	/* last component */
	char		 ni_buf[MAXPATHLEN];
	char		 ni_last[256];
	int		 ni_loopcnt;
};
#define LOOKUP		0
#define CREATE		1
#define DELETE		2
#define RENAME		3
#define FOLLOW		0x01
#define NOFOLLOW	0x00
#define WANTPARENT	0x02
#define TRAILINGSLASH	0x04	/* set by namei */
#define STRIPSLASHES	0x08

int	namei(struct nameidata *);
void	ndinit(struct nameidata *, int op, int flags, struct proc *,
	    int dirfd, const char *kpath);
void	nddone(struct nameidata *);

/* wave1-ipc: fifo_vnops.c, called by vfs_vnops.c for VFIFO vnodes */
int	fifo_open(struct vnode *, int fmode, struct proc *);
int	fifo_close(struct vnode *, int fflag, struct proc *);
int	fifo_read(struct vnode *, struct uio *, int ioflag);
int	fifo_write(struct vnode *, struct uio *, int ioflag);
int	fifo_poll(struct vnode *, int fflag, int events, struct proc *);
int	fifo_ioctl(struct vnode *, u_long, void *, int fflag);
int	fifo_kqfilter(struct vnode *, int fflag, struct knote *);
int	spec_kqfilter(struct vnode *, struct knote *);

#define VOP(vp, op)	((vp)->v_op->vop_##op)
#endif
