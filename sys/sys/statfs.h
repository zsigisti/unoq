/*
 * struct statfs, laid out exactly as OpenBSD's <sys/mount.h> (offsets
 * checked against the userland headers: size 568, mount_info at 408).
 * The per-filesystem mount_info union is opaque here.
 */
#ifndef _SYS_STATFS_H_
#define _SYS_STATFS_H_
#include <sys/types.h>

#define MFSNAMELEN	16
#define MNAMELEN	90

struct statfs {
	u_int32_t	f_flags;
	u_int32_t	f_bsize;
	u_int32_t	f_iosize;
	u_int64_t	f_blocks;
	u_int64_t	f_bfree;
	int64_t		f_bavail;
	u_int64_t	f_files;
	u_int64_t	f_ffree;
	int64_t		f_favail;
	u_int64_t	f_syncwrites;
	u_int64_t	f_syncreads;
	u_int64_t	f_asyncwrites;
	u_int64_t	f_asyncreads;
	int32_t		f_fsid[2];
	u_int32_t	f_namemax;
	uid_t		f_owner;
	u_int64_t	f_ctime;
	char		f_fstypename[MFSNAMELEN];
	char		f_mntonname[MNAMELEN];
	char		f_mntfromname[MNAMELEN];
	char		f_mntfromspec[MNAMELEN];
	char		mount_info[160] __attribute__((aligned(8)));
};
_Static_assert(sizeof(struct statfs) == 568, "statfs size");
_Static_assert(__builtin_offsetof(struct statfs, f_mntfromname) == 226, "statfs");
_Static_assert(__builtin_offsetof(struct statfs, mount_info) == 408, "statfs");

#define MNT_RDONLY	0x00000001
#define MNT_LOCAL	0x00001000
#define MNT_WAIT	1
#define MNT_NOWAIT	2
#endif
