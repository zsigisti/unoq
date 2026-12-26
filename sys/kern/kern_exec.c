/*
 * execve(): static ELF64 executables (ET_EXEC, or ET_DYN static-PIE
 * loaded at ET_DYN_BASE) and #! scripts.
 */
#include <sys/systm.h>
#include <sys/malloc.h>
#include <sys/proc.h>
#include <sys/pledge.h>
#include <sys/file.h>
#include <sys/filedesc.h>
#include <sys/vnode.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <sys/exec_elf.h>
#include <sys/uio.h>
#include <sys/syslimits.h>
#include <sys/unistd.h>
#include <machine/cpu.h>
#include <machine/cpufunc.h>
#include <uvm/uvm_extern.h>

#define ET_DYN_BASE	0x0000000001000000UL
/* the ELF interpreter (ld.so), well clear of any program image */
#define LDSO_BASE	0x0000003000000000UL
#define ARGBUF_SIZE	(256 * 1024)

struct execargs {
	char	*buf;		/* argv strings then envp strings */
	size_t	 used;
	int	 argc, envc;
};

static int
args_add(struct execargs *ea, const char *s, int user)
{
	size_t done;
	int err;

	if (user) {
		err = copyinstr(s, ea->buf + ea->used, ARGBUF_SIZE - ea->used,
		    &done);
		if (err == ENAMETOOLONG)
			return E2BIG;
		if (err)
			return err;
	} else {
		done = strlen(s) + 1;
		if (done > ARGBUF_SIZE - ea->used)
			return E2BIG;
		memcpy(ea->buf + ea->used, s, done);
	}
	ea->used += done;
	return 0;
}

static int
args_copyin(struct execargs *ea, char *const *uv, int *count)
{
	char *s;
	int err;

	*count = 0;
	if (uv == NULL)
		return 0;
	for (;;) {
		if ((err = copyin(&uv[*count], &s, sizeof(s))) != 0)
			return err;
		if (s == NULL)
			return 0;
		if ((err = args_add(ea, s, 1)) != 0)
			return err;
		(*count)++;
	}
}

/* Skip n strings from p. */
static char *
skipstr(char *p, int n)
{
	while (n--)
		p += strlen(p) + 1;
	return p;
}

/* Insert interpreter (and optional argument) in front of argv. */
static int
args_shebang(struct execargs *ea, const char *interp, const char *iarg,
    const char *path)
{
	char *old = ea->buf, *nb = malloc(ARGBUF_SIZE, M_TEMP, M_WAITOK);
	struct execargs n = { nb, 0, 0, ea->envc };
	char *rest;
	int err;

	if ((err = args_add(&n, interp, 0)) != 0)
		goto bad;
	n.argc++;
	if (iarg && *iarg) {
		if ((err = args_add(&n, iarg, 0)) != 0)
			goto bad;
		n.argc++;
	}
	if ((err = args_add(&n, path, 0)) != 0)
		goto bad;
	n.argc++;
	/* old argv[0] is replaced by the script path */
	rest = ea->argc > 0 ? skipstr(old, 1) : old;
	size_t restlen = ea->used - (rest - old);
	if (restlen > ARGBUF_SIZE - n.used) {
		err = E2BIG;
		goto bad;
	}
	memcpy(nb + n.used, rest, restlen);
	n.used += restlen;
	n.argc += ea->argc > 0 ? ea->argc - 1 : 0;
	free(old, M_TEMP, ARGBUF_SIZE);
	*ea = n;
	return 0;
bad:
	free(nb, M_TEMP, ARGBUF_SIZE);
	return err;
}

static int
elf_check(Elf64_Ehdr *eh)
{
	if (memcmp(eh->e_ident, ELFMAG, SELFMAG) != 0 ||
	    eh->e_ident[EI_CLASS] != ELFCLASS64 ||
	    eh->e_ident[EI_DATA] != ELFDATA2LSB ||
	    eh->e_machine != EM_AARCH64 ||
	    (eh->e_type != ET_EXEC && eh->e_type != ET_DYN) ||
	    eh->e_phentsize != sizeof(Elf64_Phdr) ||
	    eh->e_phnum == 0 || eh->e_phnum > 64)
		return ENOEXEC;
	return 0;
}

struct loadinfo {
	vaddr_t	entry, phdr, base, dataend;
	int	phnum;
	char	interp[MAXPATHLEN];	/* PT_INTERP, "" if static */
	vaddr_t	ldbase, ldentry;	/* where the interpreter went */
	int	linux;			/* Linux binary: use linux_sysent */
	int	wxneeded;		/* PT_OPENBSD_WXNEEDED: may break W^X */
};

static int
has_substr(const char *s, const char *sub)
{
	size_t n = strlen(sub);

	for (; *s; s++)
		if (strncmp(s, sub, n) == 0)
			return 1;
	return 0;
}

/*
 * A PT_NOTE segment owned by "GNU" (ABI tag, build-id, property) is a
 * reliable marker of a Linux-toolchain binary; OpenBSD's own ld never
 * emits one.
 */
static int
note_is_gnu(struct vnode *vp, Elf64_Phdr *p)
{
	char *buf;
	size_t off = 0;
	int found = 0;

	if (p->p_filesz < 12 || p->p_filesz > 64 * 1024)
		return 0;
	buf = malloc(p->p_filesz, M_TEMP, M_WAITOK);
	if (vn_rdwr(UIO_READ, vp, buf, p->p_filesz, p->p_offset, NULL) == 0) {
		while (off + 12 <= p->p_filesz) {
			uint32_t namesz = *(uint32_t *)(buf + off);
			uint32_t descsz = *(uint32_t *)(buf + off + 4);
			uint32_t type = *(uint32_t *)(buf + off + 8);
			size_t noff = off + 12;

			if (namesz == 0 || noff + namesz > p->p_filesz)
				break;
			if (namesz == 4 && memcmp(buf + noff, "GNU", 3) == 0 &&
			    (type == 1 || type == 3)) {
				found = 1;
				break;
			}
			off = (noff + namesz + 3) & ~3UL;
			off = (off + descsz + 3) & ~3UL;
		}
	}
	free(buf, M_TEMP, p->p_filesz);
	return found;
}

static int
elf_load(struct vmspace *vm, struct vnode *vp, Elf64_Ehdr *eh,
    struct loadinfo *li, vaddr_t dynbase)
{
	Elf64_Phdr *ph;
	size_t phsz = eh->e_phnum * sizeof(Elf64_Phdr);
	vaddr_t base = eh->e_type == ET_DYN ? dynbase : 0, lastend = 0;
	int err;

	ph = malloc(phsz, M_TEMP, M_WAITOK);
	if ((err = vn_rdwr(UIO_READ, vp, ph, phsz, eh->e_phoff, NULL)) != 0)
		goto out;

	li->base = base;
	li->entry = eh->e_entry + base;
	li->phnum = eh->e_phnum;
	li->phdr = 0;
	li->dataend = 0;
	li->interp[0] = 0;
	li->linux = 0;
	li->wxneeded = 0;
	for (int i = 0; i < eh->e_phnum; i++) {
		if (ph[i].p_type == PT_INTERP) {
			/* dynamically linked: the path of its ld.so */
			if (ph[i].p_filesz < 2 ||
			    ph[i].p_filesz > sizeof(li->interp)) {
				err = ENOEXEC;
				goto out;
			}
			if ((err = vn_rdwr(UIO_READ, vp, li->interp,
			    ph[i].p_filesz, ph[i].p_offset, NULL)) != 0)
				goto out;
			li->interp[ph[i].p_filesz - 1] = 0;
			/* /lib/ld-linux-*.so.1, /lib/ld-musl-*.so.1 */
			if (has_substr(li->interp, "linux") ||
			    has_substr(li->interp, "musl"))
				li->linux = 1;
		}
		if (ph[i].p_type == PT_NOTE && note_is_gnu(vp, &ph[i]))
			li->linux = 1;
		if (ph[i].p_type == PT_OPENBSD_WXNEEDED)
			li->wxneeded = 1;
		if (ph[i].p_type == PT_PHDR)
			li->phdr = ph[i].p_vaddr + base;
	}
	/*
	 * Fallback for static binaries with no notes: every binary the
	 * OpenBSD toolchain produces carries ELFOSABI_OPENBSD, while
	 * Linux objects are SYSV (0) or GNU/Linux (3).
	 */
	if (!li->linux && strcmp(li->interp, "/usr/libexec/ld.so") != 0 &&
	    eh->e_ident[EI_OSABI] != ELFOSABI_OPENBSD &&
	    (eh->e_ident[EI_OSABI] == ELFOSABI_SYSV ||
	    eh->e_ident[EI_OSABI] == ELFOSABI_LINUX))
		li->linux = 1;
	for (int i = 0; i < eh->e_phnum; i++) {
		Elf64_Phdr *p = &ph[i];
		vaddr_t va, end;
		off_t off, filesz;
		int prot = 0;

		if (p->p_type != PT_LOAD || p->p_memsz == 0)
			continue;
		if ((p->p_vaddr - p->p_offset) & PAGE_MASK ||
		    p->p_filesz > p->p_memsz) {
			err = ENOEXEC;
			goto out;
		}
		if (p->p_flags & PF_R)
			prot |= PROT_READ;
		if (p->p_flags & PF_W)
			prot |= PROT_WRITE;
		if (p->p_flags & PF_X)
			prot |= PROT_EXEC;
		va = trunc_page(p->p_vaddr + base);
		end = round_page(p->p_vaddr + base + p->p_memsz);
		off = p->p_offset - ((p->p_vaddr + base) - va);
		filesz = p->p_filesz + ((p->p_vaddr + base) - va);
		if (va < lastend) {
			/* shares a page with the previous segment */
			off += lastend - va;
			filesz -= lastend - va;
			va = lastend;
			if (filesz < 0)
				filesz = 0;
		}
		if (va < VM_MIN_ADDRESS || end > MMAP_BASE) {
			err = ENOEXEC;
			goto out;
		}
		if (end > va && (err = uvm_map(vm, &va, end - va, prot, 0,
		    filesz ? vp : NULL, off, filesz, 1)) != 0)
			goto out;
		if (end > lastend)
			lastend = end;
		if (li->phdr == 0 && p->p_offset <= eh->e_phoff &&
		    eh->e_phoff + phsz <= p->p_offset + p->p_filesz)
			li->phdr = p->p_vaddr + base + (eh->e_phoff -
			    p->p_offset);
		if (end > li->dataend)
			li->dataend = end;
	}
out:
	free(ph, M_TEMP, phsz);
	return err;
}

/*
 * Map the ELF interpreter (PT_INTERP, normally /usr/libexec/ld.so) at
 * LDSO_BASE.  It must be a static ET_DYN object itself; it relocates
 * itself from AUX_base and loads the program's libraries.
 */
static int
load_interp(struct proc *p, struct vmspace *vm, struct loadinfo *li)
{
	struct nameidata nd;
	struct loadinfo ld;
	Elf64_Ehdr *eh;
	struct vnode *vp;
	int err;

	ndinit(&nd, LOOKUP, FOLLOW, p, AT_FDCWD, li->interp);
	nd.ni_unveil = UNVEIL_BYPASS;	/* the program may be started: its ld.so too */
	if ((err = namei(&nd)) != 0)
		return err;
	vp = nd.ni_vp;
	nd.ni_vp = NULL;
	nddone(&nd);
	if (vp->v_type != VREG) {
		vrele(vp);
		return EACCES;
	}
	eh = malloc(sizeof(*eh), M_TEMP, M_WAITOK);
	if ((err = vn_rdwr(UIO_READ, vp, eh, sizeof(*eh), 0, NULL)) == 0 &&
	    (err = elf_check(eh)) == 0) {
		if (eh->e_type != ET_DYN)
			err = ENOEXEC;
		else if ((err = elf_load(vm, vp, eh, &ld, LDSO_BASE)) == 0 &&
		    ld.interp[0])
			err = ENOEXEC;		/* an interpreter of its own */
	}
	free(eh, M_TEMP, sizeof(*eh));
	vrele(vp);	/* the mappings hold their own references */
	if (err)
		return err;
	li->ldbase = ld.base;
	li->ldentry = ld.entry;
	return 0;
}

/* Build argc/argv/envp/auxv at the top of the new stack. */
static int
copyargs(struct proc *p, struct execargs *ea, struct loadinfo *li,
    const char *execpath, vaddr_t *spp)
{
	vaddr_t top = PS_STRINGS, strs, sp;
	size_t pathlen = strlen(execpath) + 1;
	int nptr = 1 + ea->argc + 1 + ea->envc + 1;
	uint64_t aux[] = {
		AUX_phdr, li->phdr, AUX_phent, sizeof(Elf64_Phdr),
		AUX_phnum, li->phnum, AUX_pagesz, PAGE_SIZE,
		AUX_base, li->ldbase, AUX_flags, 0, AUX_entry, li->entry,
		AUX_sun_uid, p->p_ucred->cr_uid, AUX_sun_ruid, p->p_ucred->cr_ruid,
		AUX_sun_gid, p->p_ucred->cr_gid, AUX_sun_rgid, p->p_ucred->cr_rgid,
		AUX_hwcap, cpu_hwcap(),
		AUX_openbsd_timekeep, SIGCODE_VA + SIGCODE_TK,
		AUX_openbsd_execpath, 0,
		AUX_null, 0,
	};
	uint64_t *vec;
	char *s;
	int err, i;

	strs = top - roundup(ea->used + pathlen, 16);
	sp = strs - (nptr * 8 + sizeof(aux));
	sp &= ~15UL;
	if (top - sp > MAXSSIZ / 2)
		return E2BIG;

	if ((err = copyout(ea->buf, (void *)strs, ea->used)) != 0)
		return err;
	if ((err = copyout(execpath, (void *)(strs + ea->used), pathlen)) != 0)
		return err;
	aux[nitems(aux) - 3] = strs + ea->used;	/* execpath */

	vec = malloc(nptr * 8 + sizeof(aux), M_TEMP, M_WAITOK);
	vec[0] = ea->argc;
	s = ea->buf;
	for (i = 0; i < ea->argc; i++) {
		vec[1 + i] = strs + (s - ea->buf);
		s += strlen(s) + 1;
	}
	vec[1 + ea->argc] = 0;
	for (i = 0; i < ea->envc; i++) {
		vec[2 + ea->argc + i] = strs + (s - ea->buf);
		s += strlen(s) + 1;
	}
	vec[2 + ea->argc + ea->envc] = 0;
	memcpy(&vec[nptr], aux, sizeof(aux));
	err = copyout(vec, (void *)sp, nptr * 8 + sizeof(aux));
	free(vec, M_TEMP, 0);
	if (err == 0) {
		/* struct ps_strings: argv, argc, envp, envc */
		struct { uint64_t argv; int argc; uint64_t envp; int envc; }
		    ps = { sp + 8, ea->argc, sp + 8 + (ea->argc + 1) * 8,
		    ea->envc };
		err = copyout(&ps, (void *)PS_STRINGS, sizeof(ps));
	}
	*spp = sp;
	return err;
}

int
sys_execve(struct proc *p, uint64_t *args, register_t *retval)
{
	char *path = malloc(MAXPATHLEN, M_TEMP, M_WAITOK);
	char *hdr = malloc(PAGE_SIZE, M_TEMP, M_WAITOK);
	struct execargs ea = { malloc(ARGBUF_SIZE, M_TEMP, M_WAITOK), 0, 0, 0 };
	struct nameidata nd;
	struct vnode *vp = NULL;
	struct vmspace *vm = NULL, *oldvm;
	struct loadinfo li;
	struct vattr va;
	vaddr_t sp, va_stack;
	size_t resid;
	int err, depth = 0, argc0;

	if ((err = copyinstr((void *)args[0], path, MAXPATHLEN, NULL)) != 0)
		goto bad;
	if ((err = args_copyin(&ea, (char *const *)args[1], &ea.argc)) != 0)
		goto bad;
	argc0 = ea.argc;
	if ((err = args_copyin(&ea, (char *const *)args[2], &ea.envc)) != 0)
		goto bad;
	(void)argc0;

again:
	ndinit(&nd, LOOKUP, FOLLOW, p, AT_FDCWD, path);
	nd.ni_pledge = PLEDGE_EXEC;
	nd.ni_unveil = UNVEIL_EXEC;
	if ((err = namei(&nd)) != 0)
		goto bad;
	vp = nd.ni_vp;
	nd.ni_vp = NULL;
	if (vp->v_type != VREG) {
		err = EACCES;
		goto bad;
	}
	/* not while open for writing; held until the mappings hold it */
	if ((err = vn_text_get(vp)) != 0) {
		vrele(vp);
		vp = NULL;
		goto bad;
	}
	if ((err = vn_access(vp, X_OK, p->p_ucred)) != 0)
		goto bad;
	if ((err = VOP(vp, getattr)(vp, &va)) != 0)
		goto bad;
	memset(hdr, 0, PAGE_SIZE);
	if ((err = vn_rdwr(UIO_READ, vp, hdr, PAGE_SIZE, 0, &resid)) != 0)
		goto bad;

	if (hdr[0] == '#' && hdr[1] == '!') {
		char *ip, *ia = NULL, *e;
		if (++depth > 2) {
			err = ELOOP;
			goto bad;
		}
		hdr[PAGE_SIZE - 1] = 0;
		for (e = hdr + 2; *e && *e != '\n'; e++)
			;
		*e = 0;
		for (ip = hdr + 2; *ip == ' ' || *ip == '\t'; ip++)
			;
		for (e = ip; *e && *e != ' ' && *e != '\t'; e++)
			;
		if (*e) {
			*e++ = 0;
			while (*e == ' ' || *e == '\t')
				e++;
			if (*e) {
				ia = e;
				/* strip trailing blanks */
				char *t = ia + strlen(ia);
				while (t > ia && (t[-1] == ' ' || t[-1] == '\t'))
					*--t = 0;
			}
		}
		if (*ip == 0) {
			err = ENOEXEC;
			goto bad;
		}
		char interp[MAXPATHLEN], iarg[256] = "";
		strlcpy(interp, ip, sizeof(interp));
		if (ia)
			strlcpy(iarg, ia, sizeof(iarg));
		if ((err = args_shebang(&ea, interp, iarg, path)) != 0)
			goto bad;
		strlcpy(path, interp, MAXPATHLEN);
		vn_text_put(vp);
		vrele(vp);
		vp = NULL;
		goto again;
	}

	if ((err = elf_check((Elf64_Ehdr *)hdr)) != 0)
		goto bad;

	/* ---- point of no return is after the new image is built ---- */
	vm = uvmspace_alloc();
	if ((err = elf_load(vm, vp, (Elf64_Ehdr *)hdr, &li, ET_DYN_BASE)) != 0)
		goto bad;
	/*
	 * AUX_base: a static PIE relocates itself from it, so without an
	 * interpreter it is where the program is (as OpenBSD has it).
	 */
	li.ldbase = li.linux ? 0 : li.base;
	li.ldentry = 0;
	if (li.interp[0] && (err = load_interp(p, vm, &li)) != 0)
		goto bad;
	/* promises for the next program (pledge's second argument) bind it */
	if ((p->p_p->ps_flags & PS_EXECPLEDGE) &&
	    ((va.va_mode & (S_ISUID | S_ISGID)) || li.linux)) {
		err = EACCES;
		goto bad;
	}
	va_stack = USRSTACK - MAXSSIZ;
	if ((err = uvm_map(vm, &va_stack, MAXSSIZ, PROT_READ | PROT_WRITE,
	    ME_STACK, NULL, 0, 0, 1)) != 0)
		goto bad;
	vm->vm_daddr = vm->vm_dend = round_page(li.dataend);
	p->p_p->ps_sigcode = uvm_sigcode_map(vm);

	/*
	 * Committed: the other threads exit before the address space goes.
	 * If another thread got there first (exit, exec), we unwind and die.
	 */
	if (P_HASSIBLING(p) && single_thread_set(p, SINGLE_EXIT) != 0) {
		err = EINTR;
		goto bad;
	}
	if (p->p_p->ps_single == p)
		single_thread_clear(p);
	oldvm = p->p_vmspace;
	mtx_enter(&p->p_p->ps_mtx);	/* ptrace/pagedaemon take refs under it */
	p->p_vmspace = p->p_p->ps_vmspace = vm;
	mtx_leave(&p->p_p->ps_mtx);
	pmap_activate(vm->vm_pmap);
	if ((err = copyargs(p, &ea, &li, path, &sp)) != 0) {
		/* can't fail cleanly any more: back out */
		mtx_enter(&p->p_p->ps_mtx);
		p->p_vmspace = p->p_p->ps_vmspace = oldvm;
		mtx_leave(&p->p_p->ps_mtx);
		pmap_activate(oldvm->vm_pmap);
		goto bad;
	}
	vm = NULL;
	uvmspace_free(oldvm);

	/*
	 * setuid/setgid.  issetugid(2) is about this program: what "su" or
	 * "doas" start with one identity throughout is not set-id.
	 */
	PSFLAG_CLR(p->p_p, PS_SUGID | PS_WXNEEDED);
	/*
	 * Linked with -z wxneeded: JIT compilers (node, java, erlang).  OpenBSD
	 * also wants the file system mounted wxallowed, which its installer
	 * sets on /usr/local; here packages share the root partition.
	 */
	if (li.wxneeded)
		PSFLAG_SET(p->p_p, PS_WXNEEDED);
	if ((va.va_mode & (S_ISUID | S_ISGID)) &&
	    !(p->p_p->ps_flags & PS_TRACED)) {
		struct ucred *cr = crdup(p->p_ucred);
		if (va.va_mode & S_ISUID)
			cr->cr_uid = va.va_uid;
		if (va.va_mode & S_ISGID)
			cr->cr_gid = va.va_gid;
		proc_setcred(p, cr);
	}
	if (p->p_ucred->cr_uid != p->p_ucred->cr_ruid ||
	    p->p_ucred->cr_gid != p->p_ucred->cr_rgid)
		PSFLAG_SET(p->p_p, PS_SUGID);
	if (p->p_ucred->cr_svuid != p->p_ucred->cr_uid ||
	    p->p_ucred->cr_svgid != p->p_ucred->cr_gid) {
		struct ucred *cr = crdup(p->p_ucred);
		cr->cr_svuid = cr->cr_uid;
		cr->cr_svgid = cr->cr_gid;
		proc_setcred(p, cr);
	}

	fdcloseexec(p);
	execsigs(p);
	{
		const char *b = strrchr(path, '/');
		strlcpy(p->p_p->ps_comm, b ? b + 1 : path, sizeof(p->p_p->ps_comm));
		strlcpy(p->p_p->ps_execpath, path, sizeof(p->p_p->ps_execpath));
	}
	/* keep the argument strings for ps (KERN_PROC_ARGS) */
	{
		size_t n = 0;
		char *q = ea.buf;
		int c = 0;

		mtx_enter(&p->p_p->ps_mtx);	/* sysctl reads them under it */
		for (; c < ea.argc; c++) {
			size_t l = strlen(q) + 1;
			if (n + l > sizeof(p->p_p->ps_args))
				break;
			memcpy(p->p_p->ps_args + n, q, l);
			n += l;
			q += l;
		}
		p->p_p->ps_argslen = (int)n;
		p->p_p->ps_argc = c;
		mtx_leave(&p->p_p->ps_mtx);
	}
	if (p->p_p->ps_textvp)
		vrele(p->p_p->ps_textvp);
	vn_text_put(vp);	/* the text mappings count it now */
	p->p_p->ps_textvp = vp;
	vp = NULL;
	PSFLAG_SET(p->p_p, PS_EXEC);
	if (p->p_p->ps_flags & PS_EXECPLEDGE) {
		p->p_p->ps_pledge = p->p_p->ps_execpledge;
		PSFLAG_SET(p->p_p, PS_PLEDGE);
	} else {
		PSFLAG_CLR(p->p_p, PS_PLEDGE);
		p->p_p->ps_pledge = 0;
		unveil_destroy(p->p_p);
		p->p_p->ps_uvdone = 0;
	}
	/* Linux binaries keep the linux_sysent ABI across exec(2) */
	if (li.linux)
		PSFLAG_SET(p->p_p, PS_LINUX);
	else
		PSFLAG_CLR(p->p_p, PS_LINUX);
	/*
	 * The new ld.so registers again.  A static program has none, and
	 * pledge lets it map no code from its first promise on.
	 */
	p->p_p->ps_kbind_addr = li.ldentry ? 0 : BOGO_PC;
	p->p_p->ps_kbind_cookie = 0;
	knote(&p->p_p->ps_klist, NOTE_EXEC);	/* EVFILT_PROC */
	if (p->p_p->ps_flags & PS_TRACED)	/* the tracer sees the new image */
		psignal(p, SIGTRAP);
	if (p->p_p->ps_flags & PS_PPWAIT) {
		PROCTREE_LOCK();	/* the parent sleeps on it with this interlock */
		PSFLAG_CLR(p->p_p, PS_PPWAIT);	/* vfork parent resumes */
		wakeup(p->p_p->ps_pptr);
		PROCTREE_UNLOCK();
	}
	p->p_name[0] = '\0';
	/* a dynamic program starts in ld.so, which finds it through auxv */
	cpu_exec_setregs(p, li.ldentry ? li.ldentry : li.entry, sp);
	free(path, M_TEMP, MAXPATHLEN);
	free(hdr, M_TEMP, PAGE_SIZE);
	free(ea.buf, M_TEMP, ARGBUF_SIZE);
	return EJUSTRETURN;

bad:
	if (vm)
		uvmspace_free(vm);
	if (vp) {
		vn_text_put(vp);
		vrele(vp);
	}
	free(path, M_TEMP, MAXPATHLEN);
	free(hdr, M_TEMP, PAGE_SIZE);
	free(ea.buf, M_TEMP, ARGBUF_SIZE);
	return err;
}
