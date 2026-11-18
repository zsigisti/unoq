/*
 * System V IPC: permission check (OpenBSD's sysv_ipc.c) and the sysctl
 * nodes ipcs(1) reads: kern.sysvmsg/sysvsem/sysvshm, kern.sysvipc_info,
 * kern.seminfo, kern.shminfo.
 */
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/stat.h>
#include <sys/vnode.h>
#include <sys/ipc.h>
#include <sys/sem.h>
#include <sys/shm.h>
#include <machine/cpu.h>

/*
 * Check for ipc permission: root, the owner/creator for IPC_M, else the
 * owner, group or other bits of the requested access.
 */
int
ipcperm(struct ucred *cred, struct ipc_perm *perm, int mode)
{
	mode_t mask;

	if (cred->cr_uid == 0)
		return 0;
	if (mode == IPC_M) {
		if (cred->cr_uid == perm->uid || cred->cr_uid == perm->cuid)
			return 0;
		return EPERM;
	}
	mask = 0;
	if (cred->cr_uid == perm->uid || cred->cr_uid == perm->cuid) {
		if (mode & IPC_R)
			mask |= S_IRUSR;
		if (mode & IPC_W)
			mask |= S_IWUSR;
		return (perm->mode & mask) == mask ? 0 : EACCES;
	}
	int ingroup = cred->cr_gid == perm->gid || cred->cr_gid == perm->cgid;
	for (int i = 0; !ingroup && i < cred->cr_ngroups; i++)
		ingroup = cred->cr_groups[i] == perm->gid ||
		    cred->cr_groups[i] == perm->cgid;
	if (ingroup) {
		if (mode & IPC_R)
			mask |= S_IRGRP;
		if (mode & IPC_W)
			mask |= S_IWGRP;
		return (perm->mode & mask) == mask ? 0 : EACCES;
	}
	if (mode & IPC_R)
		mask |= S_IROTH;
	if (mode & IPC_W)
		mask |= S_IWOTH;
	return (perm->mode & mask) == mask ? 0 : EACCES;
}

int
sysctl_out(void *uold, size_t *oldlen, const void *v, size_t len)
{
	int err = 0;

	if (uold) {
		if (*oldlen < len) {
			*oldlen = len;
			return ENOMEM;
		}
		err = copyout(v, uold, len);
	}
	*oldlen = len;
	return err;
}

/* mib starts after CTL_KERN */
int
sysctl_sysvipc(int *mib, u_int namelen, void *uold, size_t *oldlen)
{
	int one = 1;

	switch (mib[0]) {
	case KERN_SYSVMSG:
	case KERN_SYSVSEM:
	case KERN_SYSVSHM:
		return sysctl_out(uold, oldlen, &one, sizeof(one));
	case KERN_SYSVIPC_INFO:
		if (namelen != 2)
			return ENOTDIR;
		switch (mib[1]) {
		case KERN_SYSVIPC_MSG_INFO:
			return sysctl_sysvmsg(uold, oldlen);
		case KERN_SYSVIPC_SEM_INFO:
			return sysctl_sysvsem(NULL, 0, uold, oldlen);
		case KERN_SYSVIPC_SHM_INFO:
			return sysctl_sysvshm(NULL, 0, uold, oldlen);
		}
		return EINVAL;
	case KERN_SEMINFO:
		return sysctl_sysvsem(mib + 1, namelen - 1, uold, oldlen);
	case KERN_SHMINFO:
		return sysctl_sysvshm(mib + 1, namelen - 1, uold, oldlen);
	}
	return EOPNOTSUPP;
}

/*
 * The kern.sysvipc_info layout: an info struct, then one *_ds per slot.
 * Like OpenBSD, a short buffer gets the info struct and as many slots
 * as fit (ipcs asks for the info struct alone for totals).
 */
int
sysvipc_dump(void *uold, size_t *oldlen, const void *info, size_t infosize,
    const void *ds, size_t dssize, int nds)
{
	static const char zero[8];
	size_t room = *oldlen, n, isz = infosize;
	int err;

	/*
	 * The *_sysctl_info structs put the array at its natural alignment
	 * (shminfo and seminfo are not multiples of 8): pad the info part.
	 */
	infosize = roundup(infosize, sizeof(long));
	*oldlen = infosize + dssize * nds;
	if (uold == NULL)
		return 0;
	if (room < infosize) {
		*oldlen = 0;
		return ENOMEM;
	}
	if ((err = copyout(info, uold, isz)) != 0 || (isz < infosize &&
	    (err = copyout(zero, (char *)uold + isz, infosize - isz)) != 0))
		return err;
	n = MIN((room - infosize) / dssize, (size_t)nds);
	*oldlen = infosize + n * dssize;
	return n ? copyout(ds, (char *)uold + infosize, n * dssize) : 0;
}

/* seconds for the *_time fields (there is no gettime() yet) */
time_t
sysv_now(void)
{
	struct timespec ts;

	vfs_timestamp(&ts);
	return ts.tv_sec;
}
