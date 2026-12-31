/*
 * Vnodes: a small BSD-style VFS.
 *
 * Locking (see docs/nogiant.md):
 *  - Each mount has one sleeping reader/writer lock, mnt_lock, taken by
 *    the VOP wrappers (vfs_vops.c) around every operation: shared for
 *    the ones that only read the file system (lookup, read, readdir,
 *    getattr, ...), exclusive for the ones that change it.  Device and
 *    FIFO I/O on a file system's special files runs without it.
 *  - No file system lock is held while touching user memory with an
 *    exclusive hold: a write copies the user's data into the kernel
 *    first.  Reads copy out under the shared lock, and a page fault
 *    under it takes the faulted file's mount lock shared without
 *    waiting behind queued writers, so a fault can't close a cycle.
 *  - Order: vfs_mountlock -> address-space lock -> mnt_lock -> buffer
 *    cache -> mnt_vmtx/v_mtx.  One mnt_lock at a time per thread.
 *  - v_usecount is atomic.  Its last drop and every lookup that takes a
 *    reference to an unused cached vnode run under mnt_vmtx, so a file
 *    system's cache never hands out a vnode its inactive is freeing.
 *    v_holdcnt pins a vnode's memory (inactive in progress, sync).
 */
#ifndef _SYS_VNODE_H_
#define _SYS_VNODE_H_
#include <sys/mutex.h>
#include <sys/srwlock.h>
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
	/* optional, under mnt_vmtx: inactive would only keep it cached */
	int	(*vop_keep)(struct vnode *);
	/*
	 * Optional: the device and DEV_BSIZE block holding byte off of a
	 * regular file, and how many bytes from there are contiguous on
	 * disk.  ENXIO for a hole.  Swap files use it to do page I/O
	 * straight to the disk, past the buffer cache.
	 */
	int (*vop_bmap)(struct vnode *, off_t off, dev_t *devp,
	    daddr_t *blknop, size_t *contigp);
	/*
	 * Optional: the cached pages holding the file from off (page
	 * aligned) on, at most n, each with a reference for the caller.
	 * Read-only for it, and later writes to the file may show in them.
	 * Ends at a hole or the last whole page.  Returns how many.
	 */
	int (*vop_getpages)(struct vnode *, off_t off, int n, paddr_t *);
};

/*
 * v_usecount is atomic (vref/vrele).  v_writecount and v_textcount
 * change together with their ETXTBSY checks under v_mtx (vn_write_get,
 * vn_text_get).
 */
struct vnode {
	enum vtype	 v_type;
	u_int		 v_usecount;
	u_int		 v_holdcnt;	/* under mnt_vmtx: memory pinned */
	int		 v_writecount;
	int		 v_textcount;	/* executable mappings (ETXTBSY) */
	struct mutex	 v_mtx;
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
	struct uvn	*v_uvn;		/* pages mapped MAP_SHARED (uvm_vnode.c) */
	struct posixlock_head v_advlocks;	/* fcntl(2) POSIX record locks */
};
/*
 * kqueue: report a change to EVFILT_VNODE watchers (NOTE_* hint).  The
 * klists of all vnodes share vn_klock, FIFOs' fifo_lock (which also
 * guards their buffers); filters never call into a file system under
 * it.  Not called with a mount lock held.
 */
struct rwlock;
extern struct rwlock vn_klock, fifo_lock;
#define VN_KNOTE(vp, hint)	knote(&(vp)->v_klist, (hint))
#define VROOT		0x01		/* root of its file system */

struct fs_trim;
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
	/* optional: tell the disk what is free in one group (sys/fstrim.h) */
	int		 (*mnt_trim)(struct mount *, struct fs_trim *);
	/* a journaled one: commits.  jcheck is called as the exclusive hold
	 * ends, with the file system consistent, and commits if it is due;
	 * the syncer calls mnt_sync where jpending says so */
	void		 (*mnt_jcheck)(struct mount *);
	int		 (*mnt_jpending)(struct mount *);
	int		 (*mnt_shutdown)(struct mount *);	/* reboot: leave clean */
	struct srwlock	 mnt_lock;	/* the file system (see above) */
	struct mutex	 mnt_vmtx;	/* vnode cache, last references */
};
extern TAILQ_HEAD(mntlist, mount) mountlist;
/* mountlist, v_mountedhere, mount and unmount */
extern struct srwlock vfs_mountlock;
void	mount_init(struct mount *);
void	vinact_done(struct vnode *);	/* end of a vop_inactive that kept vp */
int	vfs_fslocked(void);		/* curproc holds a mount lock */

/* ioflag */
#define IO_APPEND	0x01
#define IO_NDELAY	0x02
#define IO_SYNC		0x04

/* vfs_subr.c */
struct vnode	*vnalloc(enum vtype, const struct vops *, void *, struct mount *);
void		 vref(struct vnode *);
void		 vrele(struct vnode *);
void		 vrele_deferred(struct vnode *);	/* no fs lock taken */
void		 vrele_init(void);
int		 vn_write_get(struct vnode *);	/* ETXTBSY if running */
void		 vn_write_put(struct vnode *);
int		 vn_text_get(struct vnode *);	/* ETXTBSY if open to write */
void		 vn_text_put(struct vnode *);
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
	uint64_t	 ni_pledge;	/* what for: PLEDGE_* it takes */
	int		 ni_unveil;	/* ... and UNVEIL_* */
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

/* ni_unveil; ndinit() sets both for reading, or creating and removing */
#define UNVEIL_READ	0x01
#define UNVEIL_WRITE	0x02
#define UNVEIL_CREATE	0x04
#define UNVEIL_EXEC	0x08
#define UNVEIL_MASK	0x0f
#define UNVEIL_PLEDGEOPEN 0x20	/* __pledge_open(): libc's own files */
#define UNVEIL_BYPASS	0x40	/* the kernel's own business */
#define FPLEDGEOPEN	0x40000000	/* vn_open()'s fmode: the same */

int	namei(struct nameidata *);
int	vn_parent(struct proc *, struct vnode *, struct vnode **);
int	unveil_check(struct proc *, struct nameidata *);
void	unveil_copy(struct process *, struct process *);
void	unveil_destroy(struct process *);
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

/*
 * VOP(vp, op) is the locking wrapper for op, or NULL where the file
 * system has no such operation.  vp is evaluated twice.
 */
#define VOP(vp, op)	((vp)->v_op->vop_##op ? vopw_##op : NULL)
int	vopw_lookup(struct vnode *, struct componentname *, struct vnode **);
int	vopw_create(struct vnode *, struct componentname *, struct vattr *,
	    struct vnode **);
int	vopw_remove(struct vnode *, struct componentname *, struct vnode *);
int	vopw_rmdir(struct vnode *, struct componentname *, struct vnode *);
int	vopw_link(struct vnode *, struct componentname *, struct vnode *);
int	vopw_rename(struct vnode *, struct componentname *, struct vnode *,
	    struct vnode *, struct componentname *, struct vnode *);
int	vopw_symlink(struct vnode *, struct componentname *, struct vattr *,
	    const char *, struct vnode **);
int	vopw_readlink(struct vnode *, struct uio *);
int	vopw_read(struct vnode *, struct uio *, int);
int	vopw_write(struct vnode *, struct uio *, int);
int	vopw_getattr(struct vnode *, struct vattr *);
int	vopw_setattr(struct vnode *, struct vattr *);
int	vopw_readdir(struct vnode *, struct uio *, int *);
int	vopw_open(struct vnode *, int, struct proc *);
int	vopw_close(struct vnode *, int, struct proc *);
int	vopw_ioctl(struct vnode *, u_long, void *, int, struct proc *);
int	vopw_poll(struct vnode *, int, struct proc *);
int	vopw_fsync(struct vnode *);
int	vopw_bmap(struct vnode *, off_t, dev_t *, daddr_t *, size_t *);
int	vopw_getpages(struct vnode *, off_t, int, paddr_t *);
int	vopw_pagein(struct vnode *, off_t, int, paddr_t);	/* uvn_fill */
int	vopw_flushpages(struct vnode *, off_t from, off_t to, char *buf);
int	vfs_sync_mount(struct mount *);		/* mnt_sync, locked */
void	vfs_commit_journals(void);		/* the syncer's part */
int	vfs_trim_mount(struct mount *, struct fs_trim *); /* mnt_trim, locked */
int	vfs_statfs_mount(struct mount *, void *);	/* mnt_statfs, locked */
#endif
