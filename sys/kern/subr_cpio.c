/* Unpack a "newc" cpio archive (the boot ramdisk) into the root tmpfs. */
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/vnode.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/fcntl.h>
#include <machine/cpu.h>

extern struct proc proc0;

static uint32_t
hex8(const char *s)
{
	uint32_t v = 0;
	for (int i = 0; i < 8; i++) {
		char c = s[i];
		v <<= 4;
		if (c >= '0' && c <= '9')
			v |= c - '0';
		else if (c >= 'a' && c <= 'f')
			v |= c - 'a' + 10;
		else if (c >= 'A' && c <= 'F')
			v |= c - 'A' + 10;
	}
	return v;
}

static void
create(const char *path, mode_t mode, uid_t uid, gid_t gid, time_t mtime,
    const char *data, size_t size)
{
	struct nameidata nd;
	struct vattr va;
	struct vnode *vp = NULL;
	int err;

	ndinit(&nd, CREATE, 0, &proc0, AT_FDCWD, path);
	if ((err = namei(&nd)) != 0) {
		printf("cpio: %s: lookup error %d\n", path, err);
		return;
	}
	if (nd.ni_vp) {
		vp = nd.ni_vp;
		vref(vp);
	} else {
		memset(&va, 0xff, sizeof(va));
		va.va_mode = mode & ALLPERMS;
		switch (mode & S_IFMT) {
		case S_IFDIR: va.va_type = VDIR; break;
		case S_IFLNK: va.va_type = VLNK; break;
		case S_IFREG: va.va_type = VREG; break;
		default:
			nddone(&nd);
			return;
		}
		if (va.va_type == VLNK) {
			char target[MAXPATHLEN];
			size_t n = MIN(size, sizeof(target) - 1);
			memcpy(target, data, n);
			target[n] = 0;
			err = VOP(nd.ni_dvp, symlink)(nd.ni_dvp, &nd.ni_cnd,
			    &va, target, &vp);
		} else
			err = VOP(nd.ni_dvp, create)(nd.ni_dvp, &nd.ni_cnd, &va,
			    &vp);
		if (err) {
			printf("cpio: %s: create error %d\n", path, err);
			nddone(&nd);
			return;
		}
	}
	nddone(&nd);
	if (vp->v_type == VREG && size)
		vn_rdwr(UIO_WRITE, vp, (void *)data, size, 0, NULL);
	memset(&va, 0xff, sizeof(va));
	va.va_mode = mode & ALLPERMS;
	va.va_uid = uid;
	va.va_gid = gid;
	va.va_mtime.tv_sec = va.va_atime.tv_sec = mtime;
	va.va_mtime.tv_nsec = va.va_atime.tv_nsec = 0;
	if (VOP(vp, setattr))
		VOP(vp, setattr)(vp, &va);
	vrele(vp);
}

void
cpio_extract(const char *buf, size_t len)
{
	size_t off = 0;
	int n = 0;

	while (off + 110 <= len) {
		const char *h = buf + off;
		if (memcmp(h, "070701", 6) && memcmp(h, "070702", 6)) {
			printf("cpio: bad magic at %zu\n", off);
			return;
		}
		uint32_t mode = hex8(h + 14), uid = hex8(h + 22),
		    gid = hex8(h + 30), mtime = hex8(h + 46),
		    fsize = hex8(h + 54), nsize = hex8(h + 94);
		const char *name = h + 110;
		size_t doff = roundup(off + 110 + nsize, 4);
		if (doff + fsize > len)
			return;
		if (strcmp(name, "TRAILER!!!") == 0)
			break;
		if (strcmp(name, ".") != 0) {
			char path[MAXPATHLEN] = "/";
			const char *nm = name;
			if (nm[0] == '.' && nm[1] == '/')
				nm += 2;
			strlcat(path, nm, sizeof(path));
			create(path, mode, uid, gid, mtime, buf + doff, fsize);
			n++;
		}
		off = roundup(doff + fsize, 4);
	}
	(void)n;
}
