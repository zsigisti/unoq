/* Machine-independent startup: from initarm() to init(8). */
#include <sys/systm.h>
#include <sys/disk.h>
#include <sys/hash.h>
#include <sys/timeout.h>
#include <sys/task.h>
#include <sys/malloc.h>
#include <sys/proc.h>
#include <sys/witness.h>
#include <sys/file.h>
#include <sys/filedesc.h>
#include <sys/vnode.h>
#include <sys/conf.h>
#include <sys/tty.h>
#include <sys/stat.h>
#include <sys/resource.h>
#include <sys/mman.h>
#include <sys/lock.h>
#include <sys/fcntl.h>
#include <sys/device.h>
#include <machine/cpu.h>
#include <uvm/uvm_extern.h>
#include <machine/cpufunc.h>
#include <uvm/uvm_extern.h>

struct process	process0;
struct proc	proc0;
static volatile int root_ready;
static struct sigacts sigacts0;
static struct filedesc *fd0;

extern char	boot_stack[];
extern const char ramdisk_start[], ramdisk_end[];

struct mount	*tmpfs_mount(const char *, mode_t);
void		 cdev_init(void);
void		 random_init(void);
void		 disk_init(void);
void		 syncer_start(void);
void		 disk_mknodes(void);
void		 time_init(void);
void		 cpio_extract(const char *, size_t);
void		 syscall_trace(int);
size_t		 malloc_inuse(void);
void		 led_rgb(int, int, int);

void
make_node(const char *path, enum vtype type, mode_t mode, dev_t dev)
{
	struct nameidata nd;
	struct vattr va;
	struct vnode *vp;

	ndinit(&nd, CREATE, 0, &proc0, AT_FDCWD, path);
	if (namei(&nd) != 0)
		return;
	if (nd.ni_vp == NULL) {
		memset(&va, 0xff, sizeof(va));
		va.va_type = type;
		va.va_mode = mode;
		va.va_rdev = dev;
		if (VOP(nd.ni_dvp, create)(nd.ni_dvp, &nd.ni_cnd, &va, &vp) == 0)
			vrele(vp);
	}
	nddone(&nd);
}

static void
mount_on(const char *path, struct mount *mp)
{
	struct nameidata nd;

	make_node(path, VDIR, 0755, 0);
	ndinit(&nd, LOOKUP, FOLLOW, &proc0, AT_FDCWD, path);
	if (namei(&nd) == 0) {
		strlcpy(mp->mnt_on, path, sizeof(mp->mnt_on));
		vfs_mount(nd.ni_vp, mp);
		nddone(&nd);
	}
}

int	ffs_mountfs(dev_t, int, const char *, struct mount **);
int	disk_byname(const char *, dev_t *);

/* root=vd0a (or sd0a ...): FFS2 root on that partition */
static struct mount *
mount_disk_root(void)
{
	const char *r = cmdline_get("root");
	char from[32];
	struct mount *mp;
	dev_t dev;
	int err;

	if (r == NULL || *r == 0 || strcmp(r, "ramdisk") == 0)
		return NULL;
	snprintf(from, sizeof(from), "/dev/%s", r);
	for (char *c = from; *c; c++)
		if (*c == ' ')
			*c = 0;
	if (disk_byname(from + 5, &dev) != 0) {
		printf("root: no disk partition %s, using the ramdisk\n", from);
		return NULL;
	}
	if (disk_isreadonly(dev))
		printf("root: %s is write-protected, mounting read-only\n", from);
	if ((err = ffs_mountfs(dev, cmdline_get("ro") != NULL ||
	    disk_isreadonly(dev), from, &mp))) {
		printf("root: cannot mount %s (error %d), using the ramdisk\n",
		    from, err);
		return NULL;
	}
	printf("root: %s (ffs%s)\n", from,
	    (mp->mnt_flag & 1) ? ", read-only" : "");
	return mp;
}

/*
 * The ramdisk is part of the kernel image, which stays reserved; once
 * root is up (it was copied into tmpfs, or the root is on disk) nothing
 * reads it again, so its frames go to the page pool.
 */
static void
ramdisk_release(void)
{
	vaddr_t s = round_page((vaddr_t)ramdisk_start);
	vaddr_t e = trunc_page((vaddr_t)ramdisk_end);
	size_t n = 0;
	paddr_t pa;

	for (vaddr_t va = s; va < e; va += PAGE_SIZE) {
		if (!pmap_kextract(va, &pa))
			continue;
		pmap_kremove(va, PAGE_SIZE);
		uvm_page_donate(trunc_page(pa));
		n++;
	}
	if (n)
		printf("memory: %zu KiB of ramdisk returned to the pool\n",
		    (size_t)(n * PAGE_SIZE / 1024));
}

static void
vfs_init_root(void)
{
	struct mount *mp = mount_disk_root();
	int disk = mp != NULL;

	if (mp == NULL)
		mp = tmpfs_mount("root", 0755);
	rootvnode = mp->mnt_root;
	strlcpy(mp->mnt_on, "/", sizeof(mp->mnt_on));
	vfs_mount(NULL, mp);
	process0.ps_cwd = rootvnode;
	vref(rootvnode);
	process0.ps_root = NULL;

	if (disk) {
		/* the on-disk root carries everything but /dev and /tmp */
	} else if ((uintptr_t)ramdisk_end > (uintptr_t)ramdisk_start) {
		cpio_extract(ramdisk_start, ramdisk_end - ramdisk_start);
		printf("root: tmpfs, %zu KiB ramdisk unpacked\n",
		    (size_t)(ramdisk_end - ramdisk_start) / 1024);
	} else
		printf("root: empty tmpfs (no ramdisk)\n");
	ramdisk_release();

	mount_on("/dev", tmpfs_mount("dev", 0755));
	make_node("/dev/console", VCHR, 0600, makedev(CDEV_CONS, 0));
	make_node("/dev/klog", VCHR, 0600, makedev(CDEV_KLOG, 0));
	make_node("/dev/ttyS0", VCHR, 0600, makedev(CDEV_CONS, 0));
	make_node("/dev/tty", VCHR, 0666, makedev(CDEV_CTTY, 0));
	make_node("/dev/null", VCHR, 0666, makedev(CDEV_MEM, 2));
	make_node("/dev/zero", VCHR, 0666, makedev(CDEV_MEM, 12));
	make_node("/dev/crash", VCHR, 0200, makedev(CDEV_MEM, 3));
	make_node("/dev/kprof", VCHR, 0600, makedev(CDEV_MEM, 4));
	make_node("/dev/fd", VDIR, 0555, 0);
	for (int i = 0; i < 64; i++) {
		char path[16];
		snprintf(path, sizeof(path), "/dev/fd/%d", i);
		make_node(path, VCHR, 0666, makedev(CDEV_FD, i));
	}
	make_node("/dev/stdin", VCHR, 0666, makedev(CDEV_FD, 0));
	make_node("/dev/stdout", VCHR, 0666, makedev(CDEV_FD, 1));
	make_node("/dev/stderr", VCHR, 0666, makedev(CDEV_FD, 2));
	make_node("/dev/random", VCHR, 0644, makedev(CDEV_RANDOM, 0));
	make_node("/dev/urandom", VCHR, 0644, makedev(CDEV_RANDOM, 0));
	make_node("/dev/arandom", VCHR, 0644, makedev(CDEV_RANDOM, 0));
	if (cdevsw[CDEV_RTC] != NULL)
		make_node("/dev/rtc", VCHR, 0644, makedev(CDEV_RTC, 0));
	if (cdevsw[CDEV_BPF] != NULL)
		make_node("/dev/bpf", VCHR, 0600, makedev(CDEV_BPF, 0));
	if (cdevsw[CDEV_PF] != NULL)
		make_node("/dev/pf", VCHR, 0600, makedev(CDEV_PF, 0));
	mount_on("/tmp", tmpfs_mount("tmp", 01777));
}

static void
proc0_init(void)
{
	struct process *pr = &process0;
	struct proc *p = &proc0;

	LIST_INIT(&pr->ps_children);
	TAILQ_INIT(&pr->ps_threads);
	mtx_init(&pr->ps_mtx, IPL_HIGH);
	klist_init_mutex(&pr->ps_klist, &pr->ps_mtx);
	pr->ps_pid = 0;
	pr->ps_flags = PS_SYSTEM;
	strlcpy(pr->ps_comm, "swapper", sizeof(pr->ps_comm));
	pr->ps_ucred = crget();
	pr->ps_sigacts = &sigacts0;
	siginit(pr->ps_sigacts);
	for (int i = 0; i < RLIM_NLIMITS; i++)
		pr->ps_rlimit[i].rlim_cur = pr->ps_rlimit[i].rlim_max =
		    RLIM_INFINITY;
	pr->ps_rlimit[RLIMIT_NOFILE].rlim_cur = 512;
	pr->ps_rlimit[RLIMIT_NOFILE].rlim_max = 4096;
	pr->ps_rlimit[RLIMIT_STACK].rlim_cur = MAXSSIZ;
	pr->ps_rlimit[RLIMIT_STACK].rlim_max = MAXSSIZ;
	pr->ps_umask = 022;
	fd0 = fdinit();
	pr->ps_fd = fd0;
	LIST_INSERT_HEAD(&allprocess, pr, ps_list);
	nprocs = 1;

	p->p_stat = SONPROC;
	p->p_flag = P_SYSTEM;
	p->p_kstack = (vaddr_t)boot_stack;
	p->p_sigstk.ss_flags = SS_DISABLE;
	process_addthread(pr, p);
	set_curproc(curcpu(), p);
	curcpu()->ci_idleproc = p;
}

int	sys_execve(struct proc *, uint64_t *, register_t *);

/*
 * pid 1 starts as a kernel thread, grows a user address space, and
 * execs init from it; its first return to EL0 is through the
 * trampoline into exception_return.
 */
static void
start_init(void *arg)
{
	static const char *const paths[] = { "/sbin/init", "/bin/init",
	    "/bin/sh", NULL };
	struct proc *p = curproc;
	struct process *pr = p->p_p;
	struct vmspace *vm;
	vaddr_t page = USRSTACK - MAXSSIZ - 0x100000;
	register_t rv[2];
	int err = ENOENT;

	while (!root_ready)
		tsleep(&root_ready, 0, "rootwait", hz);
	PFLAG_CLR(p, P_SYSTEM);
	PSFLAG_CLR(pr, PS_SYSTEM);
	pr->ps_vmspace = p->p_vmspace = vm = uvmspace_alloc();
	pmap_activate(vm->vm_pmap);
	pr->ps_fd = p->p_fd = fdinit();
	pr->ps_cwd = rootvnode;
	vref(rootvnode);
	pr->ps_sigacts = malloc(sizeof(struct sigacts), M_DEVBUF, M_WAITOK);
	siginit(pr->ps_sigacts);
	pr->ps_umask = 022;
	enterpgrp(pr, pr->ps_pid, 1);
	strlcpy(p->p_p->ps_pgrp->pg_session->s_login, "root",
	    sizeof(p->p_p->ps_pgrp->pg_session->s_login));

	/* fds 0-2 on the console, so init can talk before it sets up */
	{
		struct vnode *cvp;
		int vn_open(struct proc *, int, const char *, int, mode_t,
		    struct vnode **);
		if (vn_open(p, AT_FDCWD, "/dev/console", FREAD | FWRITE, 0,
		    &cvp) == 0) {
			struct file *fp = falloc();
			int fd;
			fp->f_type = DTYPE_VNODE;
			fp->f_ops = &vnops;
			fp->f_data = cvp;
			fp->f_flag = FREAD | FWRITE;
			fd_install(p, fp, &fd, 0);
			for (int i = 1; i < 3; i++) {
				fhold(fp);
				fd_install(p, fp, &fd, 0);
			}
		}
	}
	if (uvm_map(vm, &page, PAGE_SIZE, PROT_READ | PROT_WRITE, 0, NULL, 0,
	    0, 1) != 0)
		panic("start_init: no argument page");
	for (int i = 0; paths[i]; i++) {
		char buf[64];
		uint64_t a[3], argv[3];
		size_t n = strlen(paths[i]) + 1;

		memcpy(buf, paths[i], n);
		copyout(buf, (void *)page, n);
		argv[0] = page;
		argv[1] = 0;
		copyout(argv, (void *)(page + 128), sizeof(argv));
		a[0] = page;
		a[1] = page + 128;
		a[2] = 0;
		err = sys_execve(p, a, rv);
		if (err == EJUSTRETURN) {
			printf("init: %s\n", paths[i]);
			userret(p->p_tf);
			return;		/* to user mode */
		}
		printf("init: %s: error %d\n", paths[i], err);
	}
	panic("no init");
}

void
main(void)
{
	proc0_init();
	random_init();
	khash_init();
	uvm_init();
	cdev_init();
	log_init();
	disk_init();
	sched_init();
	{
		void malloc_debug_init(void);
		malloc_debug_init();	/* boot option mcheck */
	}
	witness_init();		/* boot option witness[=panic|selftest] */
	witness_selftest();
	/* pid 1; it waits for root_ready before touching the file system */
	initprocess = kthread_create(start_init, NULL, "init")->p_p;
	reaper_start();
	sched_start();
	uvm_swap_init();
	if (cmdline_get("strace"))
		syscall_trace(1);
	if (cmdline_get("autoreboot")) {
		extern uint64_t autoreboot_tick;
		int secs = (int)strtol(cmdline_get("autoreboot"), NULL, 0);
		autoreboot_tick = (uint64_t)(secs > 0 ? secs : 60) * hz;
	}

	/* interrupts on and autoreboot armed before drivers that could
	 * wedge the board; disks must exist before the root is mounted */
	intr_enable();
	led_rgb(0, 1, 0);	/* green: scheduler reached */
	/* wave1-net: the network stack and its NIC drivers need timeouts
	 * and task queues, so these start before the deferred drivers */
	timeout_startup();
	taskq_init();
	{
		extern void kqueue_init(void), kqueue_init_percpu(void);
		kqueue_init();		/* kqueue/knote pools */
		kqueue_init_percpu();
	}
	{
		extern void net_init(void);
		net_init();
	}
	autoconf_deferred();
	vfs_init_root();
	disk_mknodes();
	ptyinit();		/* wave1-ipc: /dev/ptm */
	{
		extern void qcuart_mknodes(void);
		qcuart_mknodes();
	}
	{
		extern void viconsole_mknodes(void);
		viconsole_mknodes();
	}
	{
		extern void qctlmm_gpio_attach(void), gpio_mknodes(void);
		qctlmm_gpio_attach();	/* no TLMM (QEMU): no /dev/gpio0 */
		gpio_mknodes();
	}
	{
		extern void audio_mknodes(void);
		audio_mknodes();
	}
	{
		extern void qcmpss_mknodes(void);
		qcmpss_mknodes();
	}
	syncer_start();
	vrele_init();
	uvn_init();
	{
		extern void memstat_start(void);
		memstat_start();	/* boot option memstat=<secs> */
	}
	if (cmdline_get("selftest")) {
		extern void selftest_start(void);
		selftest_start();
	}
	tty_kthread_start();
	{
		extern void ecm_attach(void);
		extern int ecm_present(void);
		if (ecm_present())
			ecm_attach();
	}
	time_init();
	cpu_boot_secondaries();

	root_ready = 1;
	wakeup(&root_ready);
	printf("kernel: %zu KiB malloc in use, entering scheduler\n",
	    malloc_inuse() / 1024);
	sched_idle();
}
