/*
 * Linux binary compatibility: aarch64 Linux (asm-generic) syscall ABI on
 * top of the native sysent handlers.
 *
 * A process is marked PS_LINUX by exec (kern_exec.c) when the ELF looks
 * like a Linux binary; syscall() then dispatches through linux_sysent[]
 * (generated into obj/linux_syscalls.c by tools/genlinux.py) instead of
 * sysent[].  Handlers here have the same signature as native ones and
 * mostly forward to the sys_* implementation after translating the
 * argument differences that matter:
 *
 *   - syscall numbers: the linux_sysent table maps them (linux_syscall.h)
 *   - open(2)/mmap(2)/fcntl(2)/accept4(2) flag bits have different values
 *   - *at(2) AT_* bits have different values
 *   - stat(2)/getdents64(2) return different struct layouts
 *   - clock ids, itimer ids, rlimit ids and signal numbers differ
 *   - futex opcodes differ
 *
 * Anything we cannot translate faithfully returns ENOSYS rather than
 * faking success.
 */
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/file.h>
#include <sys/filedesc.h>
#include <sys/vnode.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <sys/fcntl.h>
#include <sys/unistd.h>
#include <sys/dirent.h>
#include <sys/uio.h>
#include <sys/resource.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <sys/malloc.h>
#include <sys/signal.h>
#include <sys/poll.h>
#include <sys/linux_syscall.h>
#include <machine/cpu.h>
#include <uvm/uvm_extern.h>

#define SYSARGS	struct proc *p, uint64_t *args, register_t *retval
typedef int sy_call_t(struct proc *, uint64_t *, register_t *);

/* OpenBSD SOCK_* values (sys/sys/socket.h), kept local to avoid the
 * socket header chain */
#define SOCK_NONBLOCK	0x4000
#define SOCK_CLOEXEC	0x8000

int	linux_nolinux(struct proc *p, uint64_t *args, register_t *retval)
{
	return ENOSYS;
}

/*
 * BSD errno -> Linux (asm-generic) errno.  The two numberings agree for
 * the low common cases but diverge from EAGAIN on; syscall() applies
 * this before negating the result into x0 for PS_LINUX processes.
 * BSD-only errors with no Linux counterpart map to the closest Linux
 * errno rather than leaking a meaningless number.
 */
int
linux_errno(int e)
{
	/* Linux asm-generic errno.h values; identity where they agree */
	static const int16_t map[] = {
		[1] = 1,	/* EPERM */
		[2] = 2,	/* ENOENT */
		[3] = 3,	/* ESRCH */
		[4] = 4,	/* EINTR */
		[5] = 5,	/* EIO */
		[6] = 6,	/* ENXIO */
		[7] = 7,	/* E2BIG */
		[8] = 8,	/* ENOEXEC */
		[9] = 9,	/* EBADF */
		[10] = 10,	/* ECHILD */
		[11] = 35,	/* EDEADLK */
		[12] = 12,	/* ENOMEM */
		[13] = 13,	/* EACCES */
		[14] = 14,	/* EFAULT */
		[15] = 15,	/* ENOTBLK */
		[16] = 16,	/* EBUSY */
		[17] = 17,	/* EEXIST */
		[18] = 18,	/* EXDEV */
		[19] = 19,	/* ENODEV */
		[20] = 20,	/* ENOTDIR */
		[21] = 21,	/* EISDIR */
		[22] = 22,	/* EINVAL */
		[23] = 23,	/* ENFILE */
		[24] = 24,	/* EMFILE */
		[25] = 25,	/* ENOTTY */
		[26] = 26,	/* ETXTBSY */
		[27] = 27,	/* EFBIG */
		[28] = 28,	/* ENOSPC */
		[29] = 29,	/* ESPIPE */
		[30] = 30,	/* EROFS */
		[31] = 31,	/* EMLINK */
		[32] = 32,	/* EPIPE */
		[33] = 33,	/* EDOM */
		[34] = 34,	/* ERANGE */
		[35] = 11,	/* EAGAIN */
		[36] = 115,	/* EINPROGRESS */
		[37] = 114,	/* EALREADY */
		[38] = 88,	/* ENOTSOCK */
		[39] = 89,	/* EDESTADDRREQ */
		[40] = 90,	/* EMSGSIZE */
		[41] = 91,	/* EPROTOTYPE */
		[42] = 92,	/* ENOPROTOOPT */
		[43] = 93,	/* EPROTONOSUPPORT */
		[44] = 94,	/* ESOCKTNOSUPPORT */
		[45] = 95,	/* EOPNOTSUPP */
		[46] = 96,	/* EPFNOSUPPORT */
		[47] = 97,	/* EAFNOSUPPORT */
		[48] = 98,	/* EADDRINUSE */
		[49] = 99,	/* EADDRNOTAVAIL */
		[50] = 100,	/* ENETDOWN */
		[51] = 101,	/* ENETUNREACH */
		[52] = 102,	/* ENETRESET */
		[53] = 103,	/* ECONNABORTED */
		[54] = 104,	/* ECONNRESET */
		[55] = 105,	/* ENOBUFS */
		[56] = 106,	/* EISCONN */
		[57] = 107,	/* ENOTCONN */
		[58] = 108,	/* ESHUTDOWN */
		[59] = 109,	/* ETOOMANYREFS */
		[60] = 110,	/* ETIMEDOUT */
		[61] = 111,	/* ECONNREFUSED */
		[62] = 40,	/* ELOOP */
		[63] = 36,	/* ENAMETOOLONG */
		[64] = 112,	/* EHOSTDOWN */
		[65] = 113,	/* EHOSTUNREACH */
		[66] = 39,	/* ENOTEMPTY */
		[67] = 11,	/* EPROCLIM: no Linux errno, EAGAIN */
		[68] = 11,	/* EUSERS: no Linux errno, EAGAIN */
		[69] = 122,	/* EDQUOT */
		[70] = 116,	/* ESTALE */
		[71] = 66,	/* EREMOTE */
		[72] = 5,	/* EBADRPC: no Linux errno, EIO */
		[73] = 5,	/* ERPCMISMATCH */
		[74] = 5,	/* EPROGUNAVAIL */
		[75] = 5,	/* EPROGMISMATCH */
		[76] = 5,	/* EPROCUNAVAIL */
		[77] = 37,	/* ENOLCK */
		[78] = 38,	/* ENOSYS */
		[79] = 22,	/* EFTYPE: no Linux errno, EINVAL */
		[80] = 1,	/* EAUTH: no Linux errno, EPERM */
		[81] = 1,	/* ENEEDAUTH */
		[82] = 13,	/* EIPSEC: EACCES */
		[83] = 61,	/* ENOATTR -> ENODATA */
		[84] = 84,	/* EILSEQ */
		[85] = 123,	/* ENOMEDIUM */
		[86] = 124,	/* EMEDIUMTYPE */
		[87] = 75,	/* EOVERFLOW */
		[88] = 125,	/* ECANCELED */
		[89] = 43,	/* EIDRM */
		[90] = 42,	/* ENOMSG */
		[91] = 95,	/* ENOTSUP */
		[92] = 74,	/* EBADMSG */
		[93] = 131,	/* ENOTRECOVERABLE */
		[94] = 130,	/* EOWNERDEAD */
		[95] = 71,	/* EPROTO */
	};
	if (e >= 1 && e <= ELAST)
		return map[e];
	return e;
}

/* native handlers we forward to (same register-argument ABI) */
#define BSD(n)	extern sy_call_t sys_##n;

BSD(read)
BSD(write)
BSD(pread)
BSD(pwrite)
BSD(preadv)
BSD(pwritev)
BSD(readv)
BSD(writev)
BSD(openat)
BSD(close)
BSD(lseek)
BSD(mmap)
BSD(mprotect)
BSD(munmap)
BSD(nanosleep)
BSD(gettimeofday)
BSD(settimeofday)
BSD(getpid)
BSD(getppid)
BSD(getuid)
BSD(geteuid)
BSD(getgid)
BSD(getegid)
BSD(getthrid)
BSD(sched_yield)
BSD(dup)
BSD(dup3)
BSD(fcntl)
BSD(readlinkat)
BSD(__getcwd)
BSD(chdir)
BSD(fchdir)
BSD(chroot)
BSD(fchmod)
BSD(fchown)
BSD(ftruncate)
BSD(faccessat)
BSD(mkdirat)
BSD(unlinkat)
BSD(linkat)
BSD(symlinkat)
BSD(renameat)
BSD(truncate)
BSD(fchmodat)
BSD(fchownat)
BSD(utimensat)
BSD(fsync)
BSD(sync)
BSD(umask)
BSD(clock_gettime)
BSD(clock_getres)
BSD(clock_settime)
BSD(getitimer)
BSD(setitimer)
BSD(getrlimit)
BSD(setrlimit)
BSD(getpriority)
BSD(setpriority)
BSD(kill)
BSD(setsid)
BSD(setpgid)
BSD(getpgid)
BSD(getsid)
BSD(getgroups)
BSD(setgroups)
BSD(setuid)
BSD(seteuid)
BSD(setgid)
BSD(setegid)
BSD(setresuid)
BSD(getresuid)
BSD(setresgid)
BSD(getresgid)
BSD(exit)
BSD(wait4)
BSD(execve)
BSD(futex)
BSD(madvise)
BSD(mlockall)
BSD(munlockall)
BSD(getentropy)
BSD(pipe2)
BSD(setthrname)
BSD(getthrname)
BSD(thrkill)
BSD(flock)
int	sys_obreak(struct proc *, uint64_t *, register_t *);

/* socket-family BSD entry points take the packed-args ABI; the register
 * array layout is identical, so they can be called directly. */
int	sys_socket(struct proc *, void *, register_t *);
int	sys_socketpair(struct proc *, void *, register_t *);
int	sys_bind(struct proc *, void *, register_t *);
int	sys_listen(struct proc *, void *, register_t *);
int	sys_accept(struct proc *, void *, register_t *);
int	sys_accept4(struct proc *, void *, register_t *);
int	sys_connect(struct proc *, void *, register_t *);
int	sys_getsockname(struct proc *, void *, register_t *);
int	sys_getpeername(struct proc *, void *, register_t *);
int	sys_sendto(struct proc *, void *, register_t *);
int	sys_recvfrom(struct proc *, void *, register_t *);
int	sys_sendmsg(struct proc *, void *, register_t *);
int	sys_recvmsg(struct proc *, void *, register_t *);
int	sys_sendmmsg(struct proc *, void *, register_t *);
int	sys_recvmmsg(struct proc *, void *, register_t *);
int	sys_shutdown(struct proc *, void *, register_t *);

/* ---------------- flag translation ---------------- */

/* Linux O_* -> OpenBSD O_* for openat(2).  Bits that only change
 * performance or are meaningless here are dropped; O_PATH/O_TMPFILE
 * have no equivalent and fail with ENOSYS. */
static int
linux_open_flags(uint64_t *a)
{
	uint64_t f = a[2];
	uint64_t out = f & 3;		/* O_ACCMODE is the same */

	if (f & (1ULL << 21 | 1ULL << 22))	/* O_PATH | __O_TMPFILE */
		return -1;
	if (f & (1ULL << 6))	out |= O_CREAT;
	if (f & (1ULL << 7))	out |= O_EXCL;
	if (f & (1ULL << 8))	out |= O_NOCTTY;
	if (f & (1ULL << 9))	out |= O_TRUNC;
	if (f & (1ULL << 10))	out |= O_APPEND;
	if (f & (1ULL << 11))	out |= O_NONBLOCK;
	if (f & ((1ULL << 12) | (1ULL << 20)))
		out |= O_SYNC;		/* O_DSYNC | __O_SYNC */
	if (f & (1ULL << 13))	out |= O_ASYNC;	/* FASYNC */
	/* O_DIRECT, O_LARGEFILE, O_NOATIME: hints, drop */
	if (f & (1ULL << 16))	out |= O_DIRECTORY;
	if (f & (1ULL << 17))	out |= O_NOFOLLOW;
	if (f & (1ULL << 19))	out |= O_CLOEXEC;
	a[2] = out;
	return 0;
}

/* Linux AT_* -> OpenBSD AT_* for the *at(2) family.  Linux reuses
 * 0x200 for AT_EACCESS (faccessat) and AT_REMOVEDIR (unlinkat);
 * AT_SYMLINK_NOFOLLOW is 0x100 there and 0x02 here. */
static int
linux_at_flags(uint64_t flag, int eaccess)
{
	int out = 0;

	if (flag & 0x100)		/* AT_SYMLINK_NOFOLLOW */
		out |= AT_SYMLINK_NOFOLLOW;
	if (flag & 0x400)		/* AT_SYMLINK_FOLLOW */
		out |= AT_SYMLINK_FOLLOW;
	if (flag & 0x200)
		out |= eaccess ? AT_EACCESS : AT_REMOVEDIR;
	if (flag & ~(0x100 | 0x400 | 0x200 | 0x800 | 0x1000))
		return -1;
	return out;
}

/* ---------------- stat ---------------- */

/* asm-generic struct stat (aarch64): see include/uapi/asm-generic/stat.h */
struct linux_stat {
	uint64_t	st_dev;
	uint64_t	st_ino;
	uint32_t	st_mode;
	uint32_t	st_nlink;
	uint32_t	st_uid;
	uint32_t	st_gid;
	uint64_t	st_rdev;
	uint64_t	__pad1;
	int64_t		st_size;
	int32_t		st_blksize;
	int32_t		__pad2;
	int64_t		st_blocks;
	int64_t		l_atime;
	uint64_t	l_atime_nsec;
	int64_t		l_mtime;
	uint64_t	l_mtime_nsec;
	int64_t		l_ctime;
	uint64_t	l_ctime_nsec;
	uint32_t	__unused4;
	uint32_t	__unused5;
};

static void
linux_stat_pack(const struct stat *sb, struct linux_stat *ls)
{
	memset(ls, 0, sizeof(*ls));
	ls->st_dev = (uint32_t)sb->st_dev;
	ls->st_ino = sb->st_ino;
	ls->st_mode = sb->st_mode;
	ls->st_nlink = sb->st_nlink;
	ls->st_uid = sb->st_uid;
	ls->st_gid = sb->st_gid;
	ls->st_rdev = (uint32_t)sb->st_rdev;
	ls->st_size = sb->st_size;
	ls->st_blksize = sb->st_blksize;
	ls->st_blocks = sb->st_blocks;
	ls->l_atime = sb->st_atim.tv_sec;
	ls->l_atime_nsec = sb->st_atim.tv_nsec;
	ls->l_mtime = sb->st_mtim.tv_sec;
	ls->l_mtime_nsec = sb->st_mtim.tv_nsec;
	ls->l_ctime = sb->st_ctim.tv_sec;
	ls->l_ctime_nsec = sb->st_ctim.tv_nsec;
}

static int
linux_do_stat(struct proc *p, int dirfd, const char *upath, int follow,
    void *ubuf)
{
	char *path = malloc(MAXPATHLEN, M_TEMP, M_WAITOK);
	struct nameidata nd;
	struct stat sb;
	struct linux_stat ls;
	int err;

	if ((err = copyinstr(upath, path, MAXPATHLEN, NULL)) != 0)
		goto out;
	ndinit(&nd, LOOKUP, follow ? FOLLOW : 0, p, dirfd, path);
	if ((err = namei(&nd)) != 0)
		goto out;
	err = vn_stat(nd.ni_vp, &sb);
	nddone(&nd);
	if (err == 0) {
		linux_stat_pack(&sb, &ls);
		err = copyout(&ls, ubuf, sizeof(ls));
	}
out:
	free(path, M_TEMP, MAXPATHLEN);
	return err;
}

int
linux_newfstatat(SYSARGS)
{
	int flag = linux_at_flags(args[3], 0);

	if (flag < 0)
		return ENOSYS;
	return linux_do_stat(p, (int)args[0], (void *)args[1],
	    !(flag & AT_SYMLINK_NOFOLLOW), (void *)args[2]);
}

int
linux_fstat(SYSARGS)
{
	struct file *fp = fd_getfile(p->p_fd, (int)args[0]);
	struct stat sb;
	struct linux_stat ls;
	int err;

	if (fp == NULL)
		return EBADF;
	err = fp->f_ops->fo_stat(fp, &sb, p);
	FRELE(fp, p);
	if (err)
		return err;
	linux_stat_pack(&sb, &ls);
	return copyout(&ls, (void *)args[1], sizeof(ls));
}

/* ---------------- getdents64 ---------------- */

/* Linux dirent64: u64 ino, s64 off, u16 reclen, u8 type, char name[] */
struct linux_dirent64 {
	uint64_t	d_ino;
	int64_t		d_off;
	uint16_t	d_reclen;
	uint8_t		d_type;
	char		d_name[];
};

#define LINUX_DIRENT64_RECLEN(namlen)	(((19 + (namlen) + 1) + 7) & ~7)

static int getdents64_file(struct proc *, struct file *, uint64_t *,
    register_t *);

int
linux_getdents64(SYSARGS)
{
	struct file *fp = fd_getfile(p->p_fd, (int)args[0]);
	int err;

	if (fp == NULL)
		return EBADF;
	err = getdents64_file(p, fp, args, retval);
	FRELE(fp, p);
	return err;
}

/* the file is held */
static int
getdents64_file(struct proc *p, struct file *fp, uint64_t *args,
    register_t *retval)
{
	struct vnode *vp;
	size_t len = (size_t)args[2];
	size_t ksize, outlen = 0, resid;
	char *kbuf, *obuf;
	struct iovec iov;
	struct uio uio;
	int eof = 0, err;

	if (fp->f_type != DTYPE_VNODE)
		return ENOTDIR;
	vp = fp->f_data;
	if (vp->v_type != VDIR)
		return ENOTDIR;
	if (len == 0)
		return 0;
	/* translated records are never larger than the BSD ones, so a
	 * kernel buffer of len bytes always suffices */
	ksize = len > 1024 * 1024 ? 1024 * 1024 : len;
	if (ksize < DIRENT_RECSIZE(1))
		return EINVAL;
	kbuf = malloc(ksize, M_TEMP, M_WAITOK);
	obuf = malloc(ksize, M_TEMP, M_WAITOK);
	iov.iov_base = kbuf;
	iov.iov_len = ksize;
	off_t off = foffset_lock(fp);
	uio = (struct uio){ &iov, 1, off, ksize, UIO_SYSSPACE,
	    UIO_READ, p };
	err = VOP(vp, readdir)(vp, &uio, &eof);
	foffset_unlock(fp, err ? off : uio.uio_offset);
	if (err)
		goto out;
	resid = uio.uio_resid;

	{
		char *dp = kbuf, *end = kbuf + (ksize - resid);
		char *op = obuf;

		while (dp < end) {
			struct dirent *de = (struct dirent *)dp;
			size_t nl = de->d_namlen, rl;
			struct linux_dirent64 *ld;

			if (de->d_reclen == 0 || dp + de->d_reclen > end)
				break;
			rl = LINUX_DIRENT64_RECLEN(nl);
			if (op + rl > obuf + ksize)
				break;
			ld = (struct linux_dirent64 *)op;
			memset(ld, 0, rl);
			ld->d_ino = de->d_fileno;
			ld->d_off = de->d_off;
			ld->d_reclen = rl;
			ld->d_type = de->d_type;
			memcpy(ld->d_name, de->d_name, nl + 1);
			op += rl;
			dp += de->d_reclen;
		}
		outlen = op - obuf;
	}
	if (outlen) {
		if ((err = copyout(obuf, (void *)args[1], outlen)) != 0)
			goto out2;
	}
	retval[0] = outlen;
out2:
out:
	free(kbuf, M_TEMP, ksize);
	free(obuf, M_TEMP, ksize);
	return err;
}

/* ---------------- mmap / brk ---------------- */

int
linux_mmap(SYSARGS)
{
	uint64_t a[8];
	uint64_t f = args[3];

	memcpy(a, args, sizeof(a));
	/* Linux MAP_* -> OpenBSD MAP_*; unsupported bits are hints and
	 * are dropped, MAP_HUGETLB cannot be honoured */
	if (f & 0x040000)		/* MAP_HUGETLB */
		return ENOSYS;
	a[3] = 0;
	if (f & 1)	a[3] |= MAP_SHARED;
	if (f & 2)	a[3] |= MAP_PRIVATE;
	if (f & 0x10)	a[3] |= MAP_FIXED;
	if (f & 0x20)	a[3] |= MAP_ANON;
	/* MAP_GROWSDOWN/DENYWRITE/EXECUTABLE/LOCKED/NORESERVE/POPULATE/
	 * NONBLOCK/STACK/HUGETLB/SYNC/FIXED_NOREPLACE/UNINITIALIZED: drop.
	 * FIXED_NOREPLACE is approximated by a non-fixed hint. */
	return sys_mmap(p, a, retval);
}

int
linux_mprotect(SYSARGS)
{
	uint64_t a[3];

	memcpy(a, args, sizeof(a));
	a[2] &= 7;			/* drop PROT_GROWSDOWN/GROWSUP */
	return sys_mprotect(p, a, retval);
}

int
linux_brk(SYSARGS)
{
	/* Linux brk(2) reports the current break; on failure the break is
	 * simply unchanged, which is what vm_dend already holds */
	(void)sys_obreak(p, args, retval);
	retval[0] = p->p_vmspace->vm_dend;
	return 0;
}

/* ---------------- process ---------------- */

int
linux_exit(SYSARGS)
{
	return sys_exit(p, args, retval);
}

int
linux_exit_group(SYSARGS)
{
	return sys_exit(p, args, retval);
}

/* clone(2): only the fork-like subset is supported; anything needing
 * shared VM, threads, TLS or robust futexes is ENOSYS. */
int
linux_clone(SYSARGS)
{
	uint64_t flags = args[0];
	pid_t pid;
	int err;

	/* anything beyond plain fork + CLONE_VFORK(0x4000) needs shared
	 * VM, threads, TLS, namespaces or robust lists: not supported */
	if (flags & ~0x40ffULL)		/* exit signal + CLONE_VFORK only */
		return ENOSYS;
	/* the low byte is the child's exit signal; CLONE_VFORK is allowed */
	err = fork1(p, (flags & 0x4000) ? FORK_VFORK : 0, &pid);
	if (err == 0)
		retval[0] = pid;
	return err;
}

int
linux_set_tid_address(SYSARGS)
{
	retval[0] = p->p_p->ps_pid;
	return 0;
}

int
linux_gettid(SYSARGS)
{
	/* no kernel threads: the tid of a single-threaded process is its
	 * pid, matching Linux */
	retval[0] = p->p_p->ps_pid;
	return 0;
}

int
linux_uname(SYSARGS)
{
	/* struct utsname: six 65-byte fields */
	struct {
		char name[65];
	} u[6];

	memset(u, 0, sizeof(u));
	strlcpy(u[0].name, "Linux", sizeof(u[0].name));
	strlcpy(u[1].name, "unoq", sizeof(u[1].name));
	strlcpy(u[2].name, OSNAME, sizeof(u[2].name));
	strlcpy(u[4].name, "aarch64", sizeof(u[4].name));
	return copyout(u, (void *)args[0], sizeof(u));
}

int
linux_getrandom(SYSARGS)
{
	char *buf = (char *)args[0];
	size_t len = (size_t)args[1], done = 0;
	int err;

	if (len == 0)
		return 0;
	/* getentropy(2) tops out at 256 bytes per call */
	while (done < len) {
		size_t n = len - done > 256 ? 256 : len - done;
		uint64_t a[2] = { (uint64_t)(uintptr_t)(buf + done), n };
		if ((err = sys_getentropy(p, a, retval)) != 0)
			return err;
		done += n;
	}
	retval[0] = len;
	return 0;
}

/* ---------------- time ---------------- */

/* Linux clock ids -> OpenBSD clock ids */
static int
linux_clock_id(int c)
{
	switch (c) {
	case 0:	return CLOCK_REALTIME;
	case 1:	case 4:	case 6:	return CLOCK_MONOTONIC;
	case 2:	return CLOCK_PROCESS_CPUTIME_ID;
	case 3:	return CLOCK_THREAD_CPUTIME_ID;
	case 5:	return CLOCK_REALTIME;	/* COARSE */
	case 7:	return CLOCK_BOOTTIME;
	}
	return -1;
}

static int
linux_clock_call(sy_call_t fn, SYSARGS, int which)
{
	uint64_t a[2];
	int id = linux_clock_id(which);

	if (id < 0)
		return EINVAL;
	memcpy(a, args, sizeof(a));
	a[0] = id;
	return fn(p, a, retval);
}

int
linux_clock_gettime(SYSARGS)
{
	return linux_clock_call(sys_clock_gettime, p, args, retval,
	    (int)args[0]);
}

int
linux_clock_getres(SYSARGS)
{
	return linux_clock_call(sys_clock_getres, p, args, retval,
	    (int)args[0]);
}

int
linux_clock_settime(SYSARGS)
{
	return linux_clock_call(sys_clock_settime, p, args, retval,
	    (int)args[0]);
}

/* Linux itimer ids: REAL=0, VIRTUAL=26, PROF=27 -> BSD 0,1,2 */
static int
linux_itimer_id(int w)
{
	switch (w) {
	case 0:	return ITIMER_REAL;
	case 26:	return ITIMER_VIRTUAL;
	case 27:	return ITIMER_PROF;
	}
	return -1;
}

int
linux_getitimer(SYSARGS)
{
	uint64_t a[2];
	int id = linux_itimer_id((int)args[0]);

	if (id < 0)
		return EINVAL;
	memcpy(a, args, sizeof(a));
	a[0] = id;
	return sys_getitimer(p, a, retval);
}

int
linux_setitimer(SYSARGS)
{
	uint64_t a[3];
	int id = linux_itimer_id((int)args[0]);

	if (id < 0)
		return EINVAL;
	memcpy(a, args, sizeof(a));
	a[0] = id;
	return sys_setitimer(p, a, retval);
}

/* ---------------- rlimits ---------------- */

/* Linux RLIMIT_* -> OpenBSD (which only has 0..8) */
static int
linux_rlimit_id(int r)
{
	switch (r) {
	case 0:	case 1:	case 2:	case 3:	case 4:	case 5:
		return r;
	case 6:	return RLIMIT_NPROC;	/* linux NPROC */
	case 7:	return RLIMIT_NOFILE;	/* linux NOFILE */
	case 8:	return RLIMIT_MEMLOCK;/* linux MEMLOCK */
	}
	return -1;
}

int
linux_getrlimit(SYSARGS)
{
	uint64_t a[2];
	int id = linux_rlimit_id((int)args[0]);

	if (id < 0)
		return ENOSYS;
	memcpy(a, args, sizeof(a));
	a[0] = id;
	return sys_getrlimit(p, a, retval);
}

int
linux_setrlimit(SYSARGS)
{
	uint64_t a[2];
	int id = linux_rlimit_id((int)args[0]);

	if (id < 0)
		return ENOSYS;
	memcpy(a, args, sizeof(a));
	a[0] = id;
	return sys_setrlimit(p, a, retval);
}

/* prlimit64(pid, resource, new, old): pid 0 = self */
int
linux_prlimit64(SYSARGS)
{
	pid_t pid = (pid_t)args[0];
	struct rlimit rl;
	int id = linux_rlimit_id((int)args[1]);
	int err;

	if (pid != 0 && pid != p->p_p->ps_pid)
		return ESRCH;
	if (id < 0)
		return ENOSYS;
	if (args[3]) {
		uint64_t a[2] = { (uint64_t)id, args[3] };
		if ((err = sys_getrlimit(p, a, retval)) != 0)
			return err;
	}
	if (args[2]) {
		if ((err = copyin((void *)args[2], &rl, sizeof(rl))) != 0)
			return err;
		/* same checks as sys_setrlimit */
		if (rl.rlim_cur > rl.rlim_max)
			return EINVAL;
		if (rl.rlim_max > p->p_p->ps_rlimit[id].rlim_max &&
		    suser(p))
			return EPERM;
		p->p_p->ps_rlimit[id] = rl;
	}
	return 0;
}

/* ---------------- signals (numbers differ!) ---------------- */

/* Linux signal number -> OpenBSD, -1 = no equivalent (RT signals and
 * Linux-only ones).  Signals 1-6,8,9,11,13-15,21,22,24-28 are identical. */
static int
linux_sig(int s)
{
	static const int8_t map[] = {
		[1] = 1,	/* SIGHUP */
		[2] = 2,	/* SIGINT */
		[3] = 3,	/* SIGQUIT */
		[4] = 4,	/* SIGILL */
		[5] = 5,	/* SIGTRAP */
		[6] = 6,	/* SIGABRT */
		[7] = 10,	/* Linux BUS -> BSD 10 */
		[8] = 8,	/* SIGFPE */
		[9] = 9,	/* SIGKILL */
		[10] = 30,	/* Linux USR1 -> BSD 30 */
		[11] = 11,	/* SIGSEGV */
		[12] = 31,	/* Linux USR2 -> BSD 31 */
		[13] = 13,	/* SIGPIPE */
		[14] = 14,	/* SIGALRM */
		[15] = 15,	/* SIGTERM */
		[16] = -1,	/* STKFLT: none */
		[17] = 20,	/* Linux CHLD -> BSD 20 */
		[18] = 19,	/* Linux CONT -> BSD 19 */
		[19] = 17,	/* Linux STOP -> BSD 17 */
		[20] = 18,	/* Linux TSTP -> BSD 18 */
		[21] = 21,	/* SIGTTIN */
		[22] = 22,	/* SIGTTOU */
		[23] = 16,	/* Linux URG -> BSD 16 */
		[24] = 24,	/* SIGXCPU */
		[25] = 25,	/* SIGXFSZ */
		[26] = 26,	/* SIGVTALRM */
		[27] = 27,	/* SIGPROF */
		[28] = 28,	/* SIGWINCH */
		[29] = 23,	/* Linux IO -> BSD SIGIO 23 */
		[30] = -1,	/* PWR: none */
		[31] = 12,	/* Linux SYS -> BSD SIGSYS 12 */
	};

	if (s < 0 || s >= (int)nitems(map))
		return -1;
	return map[s];
}

int
linux_kill(SYSARGS)
{
	int sig = linux_sig((int)args[1]);
	uint64_t a[2];

	if (sig < 0 && args[1] != 0)
		return EINVAL;
	memcpy(a, args, sizeof(a));
	/* linux kill(0, sig) means the caller's process group */
	if (a[0] == 0) {
		PROCTREE_LOCK();
		a[0] = (uint64_t)(int64_t)(-p->p_p->ps_pgrp->pg_id);
		PROCTREE_UNLOCK();
	}
	a[1] = sig < 0 ? 0 : sig;
	return sys_kill(p, a, retval);
}

/* tkill(tid, sig) / tgkill(tgid, tid, sig): single-threaded, tid is the
 * process pid for the main thread */
int
linux_tkill(SYSARGS)
{
	int sig = linux_sig((int)args[1]);
	uint64_t a[3] = { args[0], sig < 0 ? 0 : sig, 0 };

	if (sig < 0 && args[1] != 0)
		return EINVAL;
	return sys_thrkill(p, a, retval);
}

int
linux_tgkill(SYSARGS)
{
	/* args: tgid, tid, sig; we only have one thread per process anyway */
	int sig = linux_sig((int)args[2]);
	uint64_t a[3] = { args[1], sig < 0 ? 0 : sig, 0 };

	if (sig < 0 && args[2] != 0)
		return EINVAL;
	if ((pid_t)args[0] != p->p_p->ps_pid)
		return ESRCH;
	return sys_thrkill(p, a, retval);
}

int	sys_sigprocmask(struct proc *, uint64_t *, register_t *);

/* Linux sigset (64 bits, bit n-1 = Linux signal n) <-> native mask.
 * Signals without a native equivalent (RT, STKFLT, PWR) are dropped. */
static sigset_t
linux_to_native_set(uint64_t ls)
{
	sigset_t m = 0;

	for (int s = 1; s < 32; s++) {
		int n = linux_sig(s);
		if ((ls & (1ULL << (s - 1))) && n > 0)
			m |= sigmask(n);
	}
	return m;
}

static uint64_t
native_to_linux_set(sigset_t m)
{
	uint64_t ls = 0;

	for (int s = 1; s < 32; s++) {
		int n = linux_sig(s);
		if (n > 0 && (m & sigmask(n)))
			ls |= 1ULL << (s - 1);
	}
	return ls;
}

/* rt_sigprocmask(how, set, oset, sigsetsize): Linux how 0/1/2 =
 * BLOCK/UNBLOCK/SETMASK, native 1/2/3; masks are 64-bit and in memory */
int
linux_rt_sigprocmask(SYSARGS)
{
	sigset_t old = p->p_sigmask;
	uint64_t ls;
	int err;

	if (args[3] != 8)
		return EINVAL;
	if (args[1]) {
		uint64_t a[2];
		register_t rv[2];

		if ((err = copyin((void *)args[1], &ls, sizeof(ls))) != 0)
			return err;
		if (args[0] > 2)
			return EINVAL;
		a[0] = args[0] + 1;	/* SIG_BLOCK 1, UNBLOCK 2, SETMASK 3 */
		a[1] = linux_to_native_set(ls);
		if ((err = sys_sigprocmask(p, a, rv)) != 0)
			return err;
	}
	if (args[2]) {
		ls = native_to_linux_set(old);
		return copyout(&ls, (void *)args[2], sizeof(ls));
	}
	return 0;
}

/*
 * rt_sigaction(sig, act, oact, sigsetsize).  The arm64 kernel layout is
 * { handler, flags, restorer, mask }.  SIG_DFL and SIG_IGN work fully;
 * a real handler is refused with ENOSYS: delivering it would need a
 * Linux signal frame and rt_sigreturn, which don't exist yet (it would
 * get an OpenBSD frame).  Rust's std, for one, copes with that.
 */
struct linux_sigaction {
	uint64_t	handler;
	uint64_t	flags;
	uint64_t	restorer;
	uint64_t	mask;
};
#define LSA_NOCLDSTOP	0x00000001
#define LSA_NOCLDWAIT	0x00000002
#define LSA_SIGINFO	0x00000004
#define LSA_ONSTACK	0x08000000
#define LSA_RESTART	0x10000000
#define LSA_NODEFER	0x40000000
#define LSA_RESETHAND	0x80000000

static const struct { uint64_t l; int n; } lsa_flags[] = {
	{ LSA_NOCLDSTOP, SA_NOCLDSTOP }, { LSA_NOCLDWAIT, SA_NOCLDWAIT },
	{ LSA_SIGINFO, SA_SIGINFO }, { LSA_ONSTACK, SA_ONSTACK },
	{ LSA_RESTART, SA_RESTART }, { LSA_NODEFER, SA_NODEFER },
	{ LSA_RESETHAND, SA_RESETHAND },
};

int
linux_rt_sigaction(SYSARGS)
{
	int sig = linux_sig((int)args[0]);
	struct linux_sigaction lsa;
	struct sigaction nsa, osa;
	int err;

	if (args[3] != 8)
		return EINVAL;
	if (sig <= 0)
		return EINVAL;
	if (args[1]) {
		if ((err = copyin((void *)args[1], &lsa, sizeof(lsa))) != 0)
			return err;
		if (lsa.handler > 1)
			return ENOSYS;		/* needs a Linux signal frame */
	}
	if ((err = setsigaction(p, sig, NULL, &osa)) != 0)
		return err;
	if (args[1]) {
		memset(&nsa, 0, sizeof(nsa));
		nsa.sa_handler = lsa.handler ? SIG_IGN : SIG_DFL;
		nsa.sa_mask = linux_to_native_set(lsa.mask);
		for (size_t i = 0; i < nitems(lsa_flags); i++)
			if (lsa.flags & lsa_flags[i].l)
				nsa.sa_flags |= lsa_flags[i].n;
		if ((err = setsigaction(p, sig, &nsa, NULL)) != 0)
			return err;
	}
	if (args[2]) {
		memset(&lsa, 0, sizeof(lsa));
		/* only DFL/IGN can be installed from the Linux side; a
		 * native handler can't be, so it never shows up here */
		lsa.handler = osa.sa_handler == SIG_IGN ? 1 : 0;
		lsa.mask = native_to_linux_set(osa.sa_mask);
		for (size_t i = 0; i < nitems(lsa_flags); i++)
			if (osa.sa_flags & lsa_flags[i].n)
				lsa.flags |= lsa_flags[i].l;
		return copyout(&lsa, (void *)args[2], sizeof(lsa));
	}
	return 0;
}

/* ppoll(fds, nfds, timeout, sigmask, sigsetsize): struct pollfd and the
 * basic POLL* bits are the same on both; the mask is a Linux sigset */
int
linux_ppoll(SYSARGS)
{
	struct timespec ts;
	uint64_t deadline = 0, ls;
	sigset_t mask;
	int nowait = 0, err;

	if (args[2]) {
		if ((err = copyin((void *)args[2], &ts, sizeof(ts))) != 0)
			return err;
		if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000)
			return EINVAL;
		if (ts.tv_sec == 0 && ts.tv_nsec == 0)
			nowait = 1;
		else
			deadline = nsecuptime() + ts.tv_sec * 1000000000ULL +
			    ts.tv_nsec;
	}
	if (args[3]) {
		if (args[4] != 8)
			return EINVAL;
		if ((err = copyin((void *)args[3], &ls, sizeof(ls))) != 0)
			return err;
		mask = linux_to_native_set(ls);
	}
	return dopoll(p, (void *)args[0], (u_int)args[1], deadline, nowait,
	    args[3] ? &mask : NULL, retval);
}

/* ---------------- futex ---------------- */

/* Linux futex op -> OpenBSD: WAIT 0->1, WAKE 1->2, REQUEUE 3->3.
 * FUTEX_PRIVATE_FLAG (0x80) is the same bit on both. */
int
linux_futex(SYSARGS)
{
	uint64_t a[6];
	uint64_t op = args[1];
	int cmd = op & 0x7f;

	memcpy(a, args, sizeof(a));
	if (op & 0x100)		/* FUTEX_CLOCK_REALTIME: abstime, skip */
		return ENOSYS;
	switch (cmd) {
	case 0:	a[1] = (op & ~0x7f) | 1;	break;	/* WAIT */
	case 1:	a[1] = (op & ~0x7f) | 2;	break;	/* WAKE */
	case 3:	a[1] = op;			break;	/* REQUEUE */
	default:
		return ENOSYS;
	}
	return sys_futex(p, a, retval);
}

/* ---------------- fcntl ---------------- */

/* Linux F_* -> OpenBSD F_* where they differ */
int
linux_fcntl(SYSARGS)
{
	uint64_t a[3];
	long cmd = (long)args[1];

	memcpy(a, args, sizeof(a));
	switch (cmd) {
	case 5:	a[1] = 7;	break;	/* F_GETLK -> BSD 7 */
	case 6:	a[1] = 8;	break;	/* F_SETLK -> BSD 8 */
	case 7:	a[1] = 9;	break;	/* F_SETLKW -> BSD 9 */
	case 8:	a[1] = 6;	break;	/* F_SETOWN -> BSD 6 */
	case 9:	a[1] = 5;	break;	/* F_GETOWN -> BSD 5 */
	case 12:	a[1] = 7;	break;	/* F_GETLK64 */
	case 13:	a[1] = 8;	break;	/* F_SETLK64 */
	case 14:	a[1] = 9;	break;	/* F_SETLKW64 */
	case 1030:	a[1] = 10;	break;	/* F_DUPFD_CLOEXEC -> BSD 10 */
	}
	return sys_fcntl(p, a, retval);
}

int
linux_dup3(SYSARGS)
{
	uint64_t a[3];
	uint64_t fl = args[2];

	if (fl & ~(1ULL << 19))		/* only O_CLOEXEC */
		return EINVAL;
	memcpy(a, args, sizeof(a));
	a[2] = (fl & (1ULL << 19)) ? O_CLOEXEC : 0;
	return sys_dup3(p, a, retval);
}

int
linux_pipe2(SYSARGS)
{
	uint64_t a[2];
	uint64_t fl = args[1];

	if (fl & ~((1ULL << 11) | (1ULL << 19)))
		return EINVAL;
	memcpy(a, args, sizeof(a));
	a[1] = ((fl & (1ULL << 11)) ? O_NONBLOCK : 0) |
	    ((fl & (1ULL << 19)) ? O_CLOEXEC : 0);
	return sys_pipe2(p, a, retval);
}

/* ---------------- file status ---------------- */

int
linux_faccessat(SYSARGS)
{
	uint64_t a[4];
	int fl = linux_at_flags(args[3], 1);

	if (fl < 0)
		return ENOSYS;
	memcpy(a, args, sizeof(a));
	a[3] = fl;
	return sys_faccessat(p, a, retval);
}

int
linux_fchmodat(SYSARGS)
{
	uint64_t a[4];
	int fl = linux_at_flags(args[3], 0);

	if (fl < 0)
		return ENOSYS;
	memcpy(a, args, sizeof(a));
	a[3] = fl;
	return sys_fchmodat(p, a, retval);
}

int
linux_fchownat(SYSARGS)
{
	uint64_t a[5];
	int fl = linux_at_flags(args[4], 0);

	if (fl < 0)
		return ENOSYS;
	memcpy(a, args, sizeof(a));
	a[4] = fl;
	return sys_fchownat(p, a, retval);
}

int
linux_unlinkat(SYSARGS)
{
	uint64_t a[3];
	int fl = linux_at_flags(args[2], 0);

	if (fl < 0)
		return ENOSYS;
	memcpy(a, args, sizeof(a));
	a[2] = fl;
	return sys_unlinkat(p, a, retval);
}

int
linux_utimensat(SYSARGS)
{
	uint64_t a[4];
	int fl = linux_at_flags(args[3], 0);

	if (fl < 0)
		return ENOSYS;
	memcpy(a, args, sizeof(a));
	a[3] = fl;
	return sys_utimensat(p, a, retval);
}

int
linux_openat(SYSARGS)
{
	uint64_t a[4];

	memcpy(a, args, sizeof(a));
	if (linux_open_flags(a) != 0)
		return ENOSYS;
	return sys_openat(p, a, retval);
}

/* linkat(olddirfd, oldpath, newdirfd, newpath, flags): linux flag
 * AT_SYMLINK_FOLLOW is 0x400, here 0x04 */
int
linux_linkat(SYSARGS)
{
	uint64_t a[5];
	uint64_t fl = args[4];

	if (fl & ~(0x400 | 0x100))
		return EINVAL;
	memcpy(a, args, sizeof(a));
	a[4] = (fl & 0x400) ? AT_SYMLINK_FOLLOW : 0;
	return sys_linkat(p, a, retval);
}

/* ---------------- sockets ---------------- */

/* Linux SOCK_NONBLOCK=0x800, SOCK_CLOEXEC=0x80000 -> BSD 0x4000/0x8000 */
static uint64_t
linux_sockflags(uint64_t t)
{
	uint64_t out = t & ~(0x800 | 0x80000);

	if (t & 0x800)
		out |= SOCK_NONBLOCK;
	if (t & 0x80000)
		out |= SOCK_CLOEXEC;
	return out;
}

int
linux_socket(SYSARGS)
{
	uint64_t a[3];

	memcpy(a, args, sizeof(a));
	a[1] = linux_sockflags(a[1]);
	return sys_socket(p, a, retval);
}

int
linux_socketpair(SYSARGS)
{
	uint64_t a[4];

	memcpy(a, args, sizeof(a));
	a[1] = linux_sockflags(a[1]);
	return sys_socketpair(p, a, retval);
}

int
linux_accept4(SYSARGS)
{
	uint64_t a[4];

	memcpy(a, args, sizeof(a));
	a[3] = linux_sockflags(a[3]);
	return sys_accept4(p, a, retval);
}

/* setsockopt/getsockopt: SOL_SOCKET level and option numbers differ;
 * leave ENOSYS until a table is written. */

/* ---------------- prctl ---------------- */

int
linux_prctl(SYSARGS)
{
	uint64_t a[3];

	switch ((int)args[0]) {
	case 15:	/* PR_SET_NAME */
		a[0] = p->p_tid;
		a[1] = args[1];
		a[2] = 0;
		return sys_setthrname(p, a, retval);
	case 16:	/* PR_GET_NAME */
		a[0] = p->p_tid;
		a[1] = args[1];
		a[2] = 16;
		return sys_getthrname(p, a, retval);
	}
	return ENOSYS;
}

/* ---------------- direct forwards ----------------
 * The argument order of these matches the Linux ABI register-for-register;
 * see the header comment for what is *not* forwarded. */

#define FWD(n)	int linux_##n(SYSARGS) { return sys_##n(p, args, retval); }

FWD(read)
FWD(write)
FWD(close)
FWD(lseek)
FWD(munmap)
FWD(nanosleep)
FWD(gettimeofday)
FWD(settimeofday)
FWD(getpid)
FWD(getppid)
FWD(getuid)
FWD(geteuid)
FWD(getgid)
FWD(getegid)
FWD(sched_yield)
FWD(dup)
FWD(readlinkat)
FWD(chdir)
FWD(fchdir)
FWD(chroot)
FWD(fchmod)
FWD(fchown)
FWD(ftruncate)
FWD(mkdirat)
FWD(symlinkat)
FWD(renameat)
FWD(truncate)
FWD(fsync)
FWD(sync)
FWD(umask)
FWD(getpriority)
FWD(setpriority)
FWD(setsid)
FWD(setpgid)
FWD(getpgid)
FWD(getsid)
FWD(getgroups)
FWD(setgroups)
FWD(setuid)
FWD(seteuid)
FWD(setgid)
FWD(setegid)
FWD(setresuid)
FWD(getresuid)
FWD(setresgid)
FWD(getresgid)
FWD(wait4)
FWD(execve)
FWD(mlockall)
FWD(munlockall)
FWD(flock)

int
linux_getcwd(SYSARGS)
{
	return sys___getcwd(p, args, retval);
}

int
linux_pread64(SYSARGS)
{
	return sys_pread(p, args, retval);
}

int
linux_pwrite64(SYSARGS)
{
	return sys_pwrite(p, args, retval);
}

FWD(readv)
FWD(writev)
FWD(preadv)
FWD(pwritev)

int
linux_fdatasync(SYSARGS)
{
	return sys_fsync(p, args, retval);
}

/* preadv2/pwritev2 add a flags word; only flags==0 is supported */
int
linux_preadv2(SYSARGS)
{
	if (args[4] != 0)
		return ENOSYS;
	return sys_preadv(p, args, retval);
}

int
linux_pwritev2(SYSARGS)
{
	if (args[4] != 0)
		return ENOSYS;
	return sys_pwritev(p, args, retval);
}

/* ---------------- sockets: packed-args ABI, same layout ---------------- */

#define SOCKFWD(n)	int linux_##n(SYSARGS) { return sys_##n(p, args, retval); }

SOCKFWD(bind)
SOCKFWD(listen)
SOCKFWD(accept)
SOCKFWD(connect)
SOCKFWD(getsockname)
SOCKFWD(getpeername)
SOCKFWD(sendto)
SOCKFWD(recvfrom)
SOCKFWD(sendmsg)
SOCKFWD(recvmsg)
SOCKFWD(sendmmsg)
SOCKFWD(recvmmsg)
SOCKFWD(shutdown)

/* sched_getaffinity(pid, len, mask): every thread may run on every CPU
 * (there is no affinity); returns the bytes written, as Linux does */
int
linux_sched_getaffinity(SYSARGS)
{
	uint64_t m = ncpus >= 64 ? ~0ULL : (1ULL << ncpus) - 1;
	size_t len = (size_t)args[1];

	if (len < sizeof(m) || (len & (sizeof(long) - 1)))
		return EINVAL;
	if (args[0] != 0 && (pid_t)args[0] != p->p_p->ps_pid) {
		PROCTREE_LOCK();
		struct process *t = prfind((pid_t)args[0]);
		PROCTREE_UNLOCK();
		if (t == NULL)
			return ESRCH;
	}
	retval[0] = sizeof(m);
	return copyout(&m, (void *)args[2], sizeof(m));
}
