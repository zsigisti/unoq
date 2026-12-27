/*
 * wave1-net: runtime glue the imported OpenBSD network code needs and
 * unoq does not otherwise have: per-CPU counters, SMR, cond(9), klist
 * stubs (kqueue is not ported yet; knote() only wakes poll/select),
 * sigio stubs, the sysctl(3) helpers, time and misc libkern bits.
 * Compiled with sys/sys/net_compat.h like the rest of the stack.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/malloc.h>
#include <sys/pool.h>
#include <sys/proc.h>
#include <sys/crit.h>
#include <sys/time.h>
#include <sys/percpu.h>
#include <sys/smr.h>
#include <sys/event.h>
#include <sys/sigio.h>
#include <sys/sysctl.h>
#include <sys/syslog.h>
#include <sys/stdarg.h>
#include <sys/rwlock.h>
#include "wg.h"
#include "pf.h"
#include <machine/cpu.h>

/* ---- globals OpenBSD keeps in param.c, init_main.c, subr_prf.c ---- */
long	nmbclust = NMBCLUSTERS;
int	securelevel;
int	splassert_ctl;
int	pdevinit_done;
int	db_active;
const char *panicstr;
struct kmem_pa_mode { int unused; };
const struct kmem_pa_mode kp_dma_contig, kp_mbuf_contig;

void
splassert_fail(int wantipl, int haveipl, const char *func)
{
	printf("splassert: %s: want %d have %d\n", func, wantipl, haveipl);
}

int
nullop(void *v)
{
	return 0;
}

int
eopnotsupp(void *v)
{
	return EOPNOTSUPP;
}

void
log(int level, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
}

int
addlog(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
	return 0;
}

/* ---- libkern ---- */
int
bcmp(const void *a, const void *b, size_t n)
{
	return memcmp(a, b, n) != 0;
}

void
explicit_bzero(void *p, size_t n)
{
	memset(p, 0, n);
	__asm volatile("" : : "r"(p) : "memory");
}

int
timingsafe_bcmp(const void *b1, const void *b2, size_t n)
{
	const unsigned char *p1 = b1, *p2 = b2;
	int ret = 0;

	for (; n > 0; n--)
		ret |= *p1++ ^ *p2++;
	return ret != 0;
}

int
ffs(int v)
{
	return __builtin_ffs(v);
}

int
fls(int v)
{
	return v ? 32 - __builtin_clz((unsigned)v) : 0;
}

int
flsl(long v)
{
	return v ? 64 - __builtin_clzl((unsigned long)v) : 0;
}

uint32_t
arc4random_uniform(uint32_t upper)
{
	uint32_t r, min;

	if (upper < 2)
		return 0;
	min = -upper % upper;
	for (;;) {
		r = arc4random();
		if (r >= min)
			break;
	}
	return r % upper;
}

void
enqueue_randomness(unsigned int v)
{
	void rnd_mix(unsigned int);

	rnd_mix(v);
}

void *
hashinit(int elements, int type, int flags, u_long *hashmask)
{
	u_long hashsize, i;
	LIST_HEAD(generic, generic) *hashtbl;

	if (elements <= 0)
		panic("hashinit: bad cnt");
	for (hashsize = 1; hashsize < elements; hashsize <<= 1)
		continue;
	hashtbl = mallocarray(hashsize, sizeof(*hashtbl), type, flags);
	if (hashtbl == NULL)
		return NULL;
	for (i = 0; i < hashsize; i++)
		LIST_INIT(&hashtbl[i]);
	*hashmask = hashsize - 1;
	return hashtbl;
}

void
hashfree(void *hash, int elements, int type)
{
	free(hash, type, 0);
}

/* ---- time ---- */
static void
kt_nanouptime(struct timespec *ts)
{
	uint64_t ns = nsecuptime();

	ts->tv_sec = ns / 1000000000ULL;
	ts->tv_nsec = ns % 1000000000ULL;
}

static void
kt_nanotime(struct timespec *ts)
{
	int64_t ns = nsecrealtime();

	ts->tv_sec = ns / 1000000000LL;
	ts->tv_nsec = ns % 1000000000LL;
}

void
nanouptime(struct timespec *ts)
{
	kt_nanouptime(ts);
}

void
nanotime(struct timespec *ts)
{
	kt_nanotime(ts);
}

void
getnanouptime(struct timespec *ts)
{
	kt_nanouptime(ts);
}

void
getnanotime(struct timespec *ts)
{
	kt_nanotime(ts);
}

void
microuptime(struct timeval *tv)
{
	struct timespec ts;

	kt_nanouptime(&ts);
	TIMESPEC_TO_TIMEVAL(tv, &ts);
}

void
getmicrouptime(struct timeval *tv)
{
	microuptime(tv);
}

void
microtime(struct timeval *tv)
{
	struct timespec ts;

	kt_nanotime(&ts);
	TIMESPEC_TO_TIMEVAL(tv, &ts);
}

void
getmicrotime(struct timeval *tv)
{
	microtime(tv);
}

void
microboottime(struct timeval *tv)
{
	int64_t ns = nsecboottime();

	tv->tv_sec = ns / 1000000000LL;
	tv->tv_usec = ns % 1000000000LL / 1000;
}

time_t
getuptime(void)
{
	return (time_t)(nsecuptime() / 1000000000ULL);
}

time_t
gettime(void)
{
	struct timespec ts;

	kt_nanotime(&ts);
	return ts.tv_sec;
}

uint64_t
getnsecuptime(void)
{
	return nsecuptime();
}

/* unoq does not suspend, so runtime and uptime are the same */
uint64_t
getnsecruntime(void)
{
	return nsecuptime();
}

int
tvtohz(const struct timeval *tv)
{
	uint64_t ns = (uint64_t)tv->tv_sec * 1000000000ULL +
	    (uint64_t)tv->tv_usec * 1000ULL;
	uint64_t t = (ns * hz + 999999999ULL) / 1000000000ULL;

	if (tv->tv_sec < 0 || (tv->tv_sec == 0 && tv->tv_usec <= 0))
		return 0;
	return t > INT_MAX ? INT_MAX : (int)t;
}

int
tstohz(const struct timespec *ts)
{
	struct timeval tv;

	TIMESPEC_TO_TIMEVAL(&tv, ts);
	return tvtohz(&tv);
}

int
ratecheck(struct timeval *lasttime, const struct timeval *mininterval)
{
	struct timeval tv, delta;
	int rv = 0;

	getmicrouptime(&tv);
	timersub(&tv, lasttime, &delta);
	if (timercmp(&delta, mininterval, >=) ||
	    (lasttime->tv_sec == 0 && lasttime->tv_usec == 0)) {
		*lasttime = tv;
		rv = 1;
	}
	return rv;
}

struct mutex ppsratecheck_mtx = MUTEX_INITIALIZER(IPL_HIGH);

/*
 * ppsratecheck(): packets (or events) per second limitation.
 */
int
ppsratecheck(struct timeval *lasttime, int *curpps, int maxpps)
{
	struct timeval tv, delta;
	int rv;

	microuptime(&tv);

	mtx_enter(&ppsratecheck_mtx);
	timersub(&tv, lasttime, &delta);

	/*
	 * check for 0,0 is so that the message will be seen at least once.
	 * if more than one second have passed since the last update of
	 * lasttime, reset the counter.
	 *
	 * we do increment *curpps even in *curpps < maxpps case, as some may
	 * try to use *curpps for stat purposes as well.
	 */
	if (maxpps == 0)
		rv = 0;
	else if ((lasttime->tv_sec == 0 && lasttime->tv_usec == 0) ||
	    delta.tv_sec >= 1) {
		*lasttime = tv;
		*curpps = 0;
		rv = 1;
	} else if (maxpps < 0)
		rv = 1;
	else if (*curpps < maxpps)
		rv = 1;
	else
		rv = 0;

	/* be careful about wrap-around */
	if (*curpps + 1 > *curpps)
		*curpps = *curpps + 1;

	mtx_leave(&ppsratecheck_mtx);

	return (rv);
}

/* ---- per-CPU memory and counters (OpenBSD subr_percpu.c, !MULTIPROCESSOR) ---- */
struct cpumem *
cpumem_get(struct pool *pp)
{
	return pool_get(pp, PR_WAITOK | PR_ZERO);
}

void
cpumem_put(struct pool *pp, struct cpumem *cm)
{
	pool_put(pp, cm);
}

struct cpumem *
cpumem_malloc(size_t sz, int type)
{
	return malloc(sz, type, M_WAITOK | M_ZERO);
}

struct cpumem *
cpumem_malloc_ncpus(struct cpumem *cm, size_t sz, int type)
{
	return cm;
}

void
cpumem_free(struct cpumem *cm, int type, size_t sz)
{
	free(cm, type, sz);
}

void *
cpumem_first(struct cpumem_iter *i, struct cpumem *cm)
{
	return cm;
}

void *
cpumem_next(struct cpumem_iter *i, struct cpumem *cm)
{
	return NULL;
}

struct cpumem *
counters_alloc(unsigned int n)
{
	KASSERT(n > 0);
	return cpumem_malloc(n * sizeof(uint64_t), M_COUNTERS);
}

struct cpumem *
counters_alloc_ncpus(struct cpumem *cm, unsigned int n)
{
	return cm;
}

void
counters_free(struct cpumem *cm, unsigned int n)
{
	cpumem_free(cm, M_COUNTERS, n * sizeof(uint64_t));
}

void
counters_read(struct cpumem *cm, uint64_t *output, unsigned int n,
    uint64_t *scratch)
{
	uint64_t *counters;
	unsigned int i;
	uint64_t s = intr_disable();

	counters = (uint64_t *)cm;
	for (i = 0; i < n; i++)
		output[i] = counters[i];
	intr_restore(s);
}

void
counters_zero(struct cpumem *cm, unsigned int n)
{
	memset(cm, 0, n * sizeof(uint64_t));
}

/*
 * ---- SMR ----
 * A reader counts its read sections in its CPU's ci_smr_depth and bumps
 * ci_smr_seq when the outermost one ends.  Read sections never sleep and
 * are critical sections (crit_enter), so a reader stays on its CPU.
 * A grace period: after the writer's stores (barrier), every other CPU
 * that is inside a section is waited for until it leaves that section
 * (its depth reaches 0 or its seq moves).  Readers run on every CPU at
 * once (route table, interface lists), so this is the real thing.
 */
static struct smr_entry_list smr_pending = SIMPLEQ_HEAD_INITIALIZER(smr_pending);
static struct mutex smr_mtx = MUTEX_INITIALIZER(IPL_HIGH);
static void smr_dispatch(void *);
static struct task smr_task = TASK_INITIALIZER(smr_dispatch, NULL);

void
smr_read_enter(void)
{
	crit_enter();
	curcpu()->ci_smr_depth++;
	__asm volatile("dmb ish" ::: "memory");
}

void
smr_read_leave(void)
{
	struct cpu_info *ci = curcpu();

	KASSERT(ci->ci_smr_depth > 0);
	__asm volatile("dmb ish" ::: "memory");
	if (--ci->ci_smr_depth == 0)
		ci->ci_smr_seq++;
	crit_exit();
}

static void
smr_grace(void)
{
	uint64_t seq[MAXCPUS];
	int busy[MAXCPUS], self = cpu_number();

	__asm volatile("dmb ish" ::: "memory");
	for (int i = 0; i < ncpus; i++) {
		busy[i] = i != self && cpu_info[i].ci_smr_depth != 0;
		seq[i] = cpu_info[i].ci_smr_seq;
	}
	for (int i = 0; i < ncpus; i++) {
		unsigned long spins = 0;
		while (busy[i] && cpu_info[i].ci_smr_depth != 0 &&
		    cpu_info[i].ci_smr_seq == seq[i]) {
			__asm volatile("yield");
			if (++spins == (1UL << 30))
				printf("smr: cpu%d stuck in a read section\n",
				    i);
		}
	}
	__asm volatile("dmb ish" ::: "memory");
}

static void
smr_dispatch(void *arg)
{
	struct smr_entry_list list;
	struct smr_entry *smr;

	mtx_enter(&smr_mtx);
	list = smr_pending;
	SIMPLEQ_INIT(&smr_pending);
	mtx_leave(&smr_mtx);
	if (SIMPLEQ_EMPTY(&list))
		return;
	smr_grace();
	/* SIMPLEQ copies keep a stale tail pointer: walk by next only */
	smr = SIMPLEQ_FIRST(&list);
	while (smr != NULL) {
		struct smr_entry *next = SIMPLEQ_NEXT(smr, smr_list);
		smr->smr_func(smr->smr_arg);
		smr = next;
	}
}

void
smr_call_impl(struct smr_entry *smr, void (*func)(void *), void *arg,
    int expedite)
{
	smr->smr_func = func;
	smr->smr_arg = arg;
	mtx_enter(&smr_mtx);
	SIMPLEQ_INSERT_TAIL(&smr_pending, smr, smr_list);
	mtx_leave(&smr_mtx);
	task_add(systq, &smr_task);
}

void
smr_barrier_impl(int expedite)
{
	/* wait out the current readers; a flush also runs the callbacks */
	smr_grace();
	if (expedite)
		smr_dispatch(NULL);
}

/* ---- cond(9) ---- */
void
cond_init(struct cond *c)
{
	c->c_wait = 1;
}

static int
cond_signalled(const void *arg)
{
	const struct cond *c = arg;

	return __atomic_load_n(&c->c_wait, __ATOMIC_ACQUIRE) == 0;
}

void
cond_wait(struct cond *c, const char *wmesg)
{
	while (!cond_signalled(c))
		tsleep_unless(c, PWAIT, wmesg, hz, cond_signalled, c);
}

void
cond_signal_handler(void *arg)
{
	struct cond *c = arg;

	__atomic_store_n(&c->c_wait, 0, __ATOMIC_RELEASE);
	wakeup(c);
}

/* klist / knote: sys/kern/kern_event.c (OpenBSD's, imported) */

/* ---- SIGIO (F_SETOWN/FIOASYNC delivery): kern_sigio.c ---- */

/* ---- TCP debugging (SO_DEBUG): tcp_debug.c is not ported ---- */
struct tcpcb;
struct tcpiphdr;
void
tcp_trace(short act, short ostate, struct tcpcb *tp, struct tcpcb *otp,
    caddr_t headers, int req, int len)
{
}

/* ---- sysctl(3) helpers (OpenBSD kern_sysctl.c) ---- */
struct rwlock sysctl_lock = RWLOCK_INITIALIZER("sysctllk");

int
sysctl_vslock(void *addr, size_t len)
{
	return rw_enter(&sysctl_lock, RW_WRITE | RW_INTR);
}

void
sysctl_vsunlock(void *addr, size_t len)
{
	rw_exit_write(&sysctl_lock);
}

int
sysctl_int(void *oldp, size_t *oldlenp, void *newp, size_t newlen, int *valp)
{
	return (sysctl_int_bounded(oldp, oldlenp, newp, newlen, valp,
	    INT_MIN, INT_MAX));
}

/*
 * As above, but read-only.
 */
int
sysctl_rdint(void *oldp, size_t *oldlenp, void *newp, int val)
{
	int error = 0;

	if (oldp && *oldlenp < sizeof(int))
		return (ENOMEM);
	if (newp)
		return (EPERM);
	*oldlenp = sizeof(int);
	if (oldp)
		error = copyout((caddr_t)&val, oldp, sizeof(int));
	return (error);
}

int
sysctl_securelevel_int(void *oldp, size_t *oldlenp, void *newp, size_t newlen,
    int *valp)
{
	if ((int)atomic_load_int(&securelevel) > 0)
		return (sysctl_rdint(oldp, oldlenp, newp, *valp));
	return (sysctl_int(oldp, oldlenp, newp, newlen, valp));
}

/*
 * Read-only or bounded integer values.
 */
int
sysctl_int_bounded(void *oldp, size_t *oldlenp, void *newp, size_t newlen,
    int *valp, int minimum, int maximum)
{
	int oldval, newval;
	int error;

	/* read only */
	if (newp != NULL && minimum > maximum)
		return (EPERM);

	if (oldp != NULL && *oldlenp < sizeof(int))
		return (ENOMEM);
	if (newp != NULL && newlen != sizeof(int))
		return (EINVAL);
	*oldlenp = sizeof(int);

	/* copyin() may sleep, call it first */
	if (newp != NULL) {
		if ((error = copyin(newp, &newval, sizeof(int))))
			return (error);
		/* outside limits */
		if (newval < minimum || maximum < newval)
			return (EINVAL);
	}
	if (oldp != NULL) {
		if (newp != NULL)
			oldval = atomic_swap_uint(valp, newval);
		else
			oldval = atomic_load_int(valp);
		if ((error = copyout(&oldval, oldp, sizeof(int)))) {
			/* new value has been set although user gets error */
			return (error);
		}
	} else if (newp != NULL)
		atomic_store_int(valp, newval);

	return (0);
}

/*
 * Array of read-only or bounded integer values.
 */
int
sysctl_bounded_arr(const struct sysctl_bounded_args *valpp, u_int valplen,
    int *name, u_int namelen, void *oldp, size_t *oldlenp, void *newp,
    size_t newlen)
{
	u_int i;
	if (namelen != 1)
		return (ENOTDIR);
	for (i = 0; i < valplen; ++i) {
		if (valpp[i].mib == name[0]) {
			return (sysctl_int_bounded(oldp, oldlenp, newp, newlen,
			    valpp[i].var, valpp[i].minimum, valpp[i].maximum));
		}
	}
	return (EOPNOTSUPP);
}

/*
 * Validate parameters and get old parameters
 * for an integer-valued sysctl function.
 */
int
sysctl_struct(void *oldp, size_t *oldlenp, void *newp, size_t newlen, void *sp,
    size_t len)
{
	int error = 0;

	if (oldp && *oldlenp < len)
		return (ENOMEM);
	if (newp && newlen > len)
		return (EINVAL);
	if (oldp) {
		*oldlenp = len;
		error = copyout(sp, oldp, len);
	}
	if (error == 0 && newp)
		error = copyin(newp, sp, len);
	return (error);
}

int
sysctl_rdstruct(void *oldp, size_t *oldlenp, void *newp, const void *sp,
    size_t len)
{
	int error = 0;

	if (oldp && *oldlenp < len)
		return (ENOMEM);
	if (newp)
		return (EPERM);
	*oldlenp = len;
	if (oldp)
		error = copyout(sp, oldp, len);
	return (error);
}

/*
 * ---- network initialisation ----
 * OpenBSD's main() order: mbufs and sockets, the interface layer and
 * its softnet task queues, the default routing table, lo0, then the
 * protocol domains.  Needs timeouts and task queues running.
 */
void	mbinit(void);
void	soinit(void);
void	ifinit(void);
void	softnet_init(void);
void	rtable_init(void);
void	loopattach(int);
void	domaininit(void);
void	bpfilterattach(int);

void
net_init(void)
{
	extern void wgattach(int), pfattach(int), pf_cdev_attach(void);
	extern void stoeplitz_init(void);

	/* boot, one thread: no locks needed */
	mbinit();
	soinit();
	ifinit();
	softnet_init();
	rtable_init();
	loopattach(1);
	bpfilterattach(1);
#if NWG > 0
	wgattach(1);
#endif
#if NPF > 0
	stoeplitz_init();	/* pf hashes its states with it */
	pfattach(1);
	pf_cdev_attach();
#endif
	pdevinit_done = 1;
	domaininit();
}

/*
 * ---- sysctl kern.file (KERN_FILE) ----
 * fstat(1) and netstat(1) (kvm_getfiles) read open files this way.
 * BYFILE walks filehead, BYPID/BYUID the process descriptor tables.
 */
#include <sys/file.h>
#include <sys/filedesc.h>
#include <sys/vnode.h>
#include <sys/socketvar.h>
#include <sys/protosw.h>
#include <sys/domain.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/unpcb.h>
#include <net/if.h>
#include <net/route.h>
#include <netinet/in.h>
#include <netinet/ip.h>
#include <netinet/in_pcb.h>
#include <netinet/tcp.h>
#include <netinet/tcp_timer.h>
#include <netinet/tcp_var.h>

#define PTRTOINT64(_x)	((u_int64_t)(u_long)(_x))

static void
fill_file(struct kinfo_file *kf, struct file *fp, struct filedesc *fdp,
    int fd, struct process *owner, struct proc *p, int show_pointers)
{
	memset(kf, 0, sizeof(*kf));
	kf->fd_fd = fd;
	if (show_pointers) {
		kf->f_fileaddr = PTRTOINT64(fp);
		kf->f_ucred = PTRTOINT64(fp->f_cred);
		kf->f_ops = PTRTOINT64(fp->f_ops);
		kf->f_data = PTRTOINT64(fp->f_data);
	}
	kf->f_flag = fp->f_flag;
	kf->f_iflags = fp->f_iflags;
	kf->f_type = fp->f_type;
	kf->f_count = fp->f_count;
	if (fp->f_cred != NULL) {
		kf->f_uid = fp->f_cred->cr_uid;
		kf->f_gid = fp->f_cred->cr_gid;
	}
	kf->f_offset = fp->f_offset;
	kf->f_rxfer = fp->f_rxfer;
	kf->f_rwfer = fp->f_wxfer;
	kf->f_rbytes = fp->f_rbytes;
	kf->f_wbytes = fp->f_wbytes;

	switch (kf->f_type) {
	case DTYPE_VNODE: {
		struct vnode *vp = fp->f_data;
		struct vattr va;

		kf->v_type = vp->v_type;
		kf->v_flag = vp->v_flag;
		if (show_pointers) {
			kf->v_data = PTRTOINT64(vp->v_data);
			kf->v_mount = PTRTOINT64(vp->v_mount);
		}
		if (vp->v_mount)
			strlcpy(kf->f_mntonname, vp->v_mount->mnt_on,
			    sizeof(kf->f_mntonname));
		if (VOP(vp, getattr)(vp, &va) == 0) {
			kf->va_fileid = va.va_fileid;
			kf->va_mode = vttoif(va.va_type) | va.va_mode;
			kf->va_size = va.va_size;
			kf->va_rdev = va.va_rdev;
			kf->va_fsid = va.va_fsid & 0xffffffff;
			kf->va_nlink = va.va_nlink;
		}
		break;
	}
	case DTYPE_SOCKET: {
		struct socket *so = fp->f_data;

		solock_shared(so);
		kf->so_type = so->so_type;
		kf->so_state = so->so_state | so->so_snd.sb_state |
		    so->so_rcv.sb_state;
		kf->so_pcb = show_pointers ? PTRTOINT64(so->so_pcb) : -1;
		kf->so_protocol = so->so_proto->pr_protocol;
		kf->so_family = so->so_proto->pr_domain->dom_family;
		kf->so_rcv_cc = so->so_rcv.sb_cc;
		kf->so_snd_cc = so->so_snd.sb_cc;
		if (so->so_pcb != NULL && kf->so_family == AF_INET) {
			struct inpcb *inp = so->so_pcb;

			if (show_pointers)
				kf->inp_ppcb = PTRTOINT64(inp->inp_ppcb);
			kf->inp_lport = inp->inp_lport;
			kf->inp_laddru[0] = inp->inp_laddr.s_addr;
			kf->inp_fport = inp->inp_fport;
			kf->inp_faddru[0] = inp->inp_faddr.s_addr;
			kf->inp_rtableid = inp->inp_rtableid;
			if (so->so_type == SOCK_RAW)
				kf->inp_proto = inp->inp_ip.ip_p;
			if (so->so_proto->pr_protocol == IPPROTO_TCP &&
			    inp->inp_ppcb != NULL) {
				struct tcpcb *tp = intotcpcb(inp);

				kf->t_rcv_wnd = tp->rcv_wnd;
				kf->t_snd_wnd = tp->snd_wnd;
				kf->t_snd_cwnd = tp->snd_cwnd;
				kf->t_state = tp->t_state;
			}
		} else if (so->so_pcb != NULL && kf->so_family == AF_UNIX) {
			struct unpcb *unp = so->so_pcb;

			kf->f_msgcount = unp->unp_msgcount;
			if (show_pointers) {
				kf->unp_conn = PTRTOINT64(unp->unp_conn);
				kf->v_un = PTRTOINT64(unp->unp_vnode);
				kf->unp_addr = PTRTOINT64(unp->unp_addr);
			}
			if (unp->unp_addr != NULL) {
				struct sockaddr_un *un = mtod(unp->unp_addr,
				    struct sockaddr_un *);
				size_t n = un->sun_len -
				    offsetof(struct sockaddr_un, sun_path);
				memcpy(kf->unp_path, un->sun_path,
				    MIN(n, sizeof(kf->unp_path) - 1));
			}
		}
		sounlock_shared(so);
		break;
	}
	}
	if (owner != NULL) {
		kf->p_pid = owner->ps_pid;
		mtx_enter(&owner->ps_mtx);	/* setuid replaces ps_ucred */
		kf->p_uid = owner->ps_ucred->cr_uid;
		kf->p_gid = owner->ps_ucred->cr_gid;
		strlcpy(kf->p_comm, owner->ps_comm, sizeof(kf->p_comm));
		mtx_leave(&owner->ps_mtx);
		kf->p_tid = -1;
	}
	if (fdp != NULL && fd >= 0) {
		int fl = fd_getflags(fdp, fd);
		kf->fd_ofileflags = fl < 0 ? 0 : fl;
	}
}

int
sysctl_file(int *name, u_int namelen, char *where, size_t *sizep,
    struct proc *p)
{
	struct kinfo_file *kf;
	struct file *fp;
	struct process *q;
	size_t buflen, elem_size, elem_count, outsize;
	char *dp = where;
	int arg, error = 0, show_pointers;
	size_t needed = 0;
	u_int op;

	if (namelen != 4)
		return (namelen > 4 ? ENOTDIR : EINVAL);
	if (name[2] < 1 || (size_t)name[2] > sizeof(*kf))
		return (EINVAL);
	buflen = where != NULL ? *sizep : 0;
	op = name[0];
	arg = name[1];
	elem_size = name[2];
	elem_count = name[3];
	outsize = MIN(sizeof(*kf), elem_size);
	show_pointers = suser(p) == 0;
	kf = malloc(sizeof(*kf), M_TEMP, M_WAITOK);

#define FILLIT(fp, fdp, i, owner) do {					\
	if (buflen >= elem_size && elem_count > 0) {			\
		fill_file(kf, fp, fdp, i, owner, p, show_pointers);	\
		error = copyout(kf, dp, outsize);			\
		if (error)						\
			break;						\
		dp += elem_size;					\
		buflen -= elem_size;					\
		elem_count--;						\
	}								\
	needed += elem_size;						\
} while (0)

	/*
	 * Files and processes are collected and held under their locks,
	 * then filled in and copied out one by one without them (copyout
	 * sleeps; things come and go meanwhile).
	 */
	switch (op) {
	case KERN_FILE_BYFILE: {
		int nmax = maxfiles, n = 0;
		struct file **fps = mallocarray(nmax, sizeof(*fps), M_TEMP,
		    M_WAITOK);

		mtx_enter(&filelist_mtx);
		LIST_FOREACH(fp, &filehead, f_list) {
			if (n == nmax)
				break;
			if (fp->f_iflags & FIF_LARVAL)
				continue;
			if (arg != 0 && fp->f_type != arg)
				continue;
			if (fhold_live(fp))
				fps[n++] = fp;
		}
		mtx_leave(&filelist_mtx);
		for (int i = 0; i < n; i++) {
			if (!error)
				FILLIT(fps[i], NULL, -1, NULL);
			FRELE(fps[i], p);
		}
		free(fps, M_TEMP, nmax * sizeof(*fps));
		break;
	}
	case KERN_FILE_BYPID:
	case KERN_FILE_BYUID: {
		int nmax = 1024, n = 0;
		struct process **prs = mallocarray(nmax, sizeof(*prs), M_TEMP,
		    M_WAITOK);
		struct filedesc **fdps = mallocarray(nmax, sizeof(*fdps),
		    M_TEMP, M_WAITOK);

		PROCTREE_LOCK();
		LIST_FOREACH(q, &allprocess, ps_list) {
			if (n == nmax)
				break;
			if (q->ps_flags & (PS_SYSTEM | PS_EXITING | PS_ZOMBIE))
				continue;
			if (op == KERN_FILE_BYPID && arg >= 0 &&
			    q->ps_pid != arg)
				continue;
			mtx_enter(&q->ps_mtx);
			if (q->ps_fd != NULL && (op != KERN_FILE_BYUID ||
			    arg < 0 || q->ps_ucred->cr_uid == (uid_t)arg)) {
				fdhold(q->ps_fd);
				fdps[n] = q->ps_fd;
				process_hold(q);
				prs[n++] = q;
			}
			mtx_leave(&q->ps_mtx);
		}
		PROCTREE_UNLOCK();
		for (int j = 0; j < n; j++) {
			struct filedesc *fdp = fdps[j];

			for (int i = 0; !error && i <= fdp->fd_lastfile; i++) {
				if ((fp = fd_getfile(fdp, i)) == NULL)
					continue;
				FILLIT(fp, fdp, i, prs[j]);
				FRELE(fp, p);
			}
			fdrele(fdp);
			process_rele(prs[j]);
		}
		free(prs, M_TEMP, nmax * sizeof(*prs));
		free(fdps, M_TEMP, nmax * sizeof(*fdps));
		break;
	}
	default:
		error = EINVAL;
	}
	free(kf, M_TEMP, sizeof(*kf));
	if (!error) {
		if (where == NULL)
			needed += KERN_FILESLOP * elem_size;
		else if (*sizep < needed)
			error = ENOMEM;
		*sizep = needed;
	}
	return (error);
#undef FILLIT
}

/*
 * IP-in-IP (gif/ipip) is not ported: in6_proto.c still lists it for
 * IPPROTO_IPV4/IPV6 payloads, so such packets are dropped here.
 */
int
ipip_input(struct mbuf **mp, int *offp, int proto, int af,
    struct netstack *ns)
{
	m_freemp(mp);
	return IPPROTO_DONE;
}
