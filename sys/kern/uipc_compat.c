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
#include <sys/time.h>
#include <sys/percpu.h>
#include <sys/smr.h>
#include <sys/event.h>
#include <sys/sigio.h>
#include <sys/sysctl.h>
#include <sys/syslog.h>
#include <sys/stdarg.h>
#include <sys/rwlock.h>
#include <machine/cpu.h>

/* ---- globals OpenBSD keeps in param.c, init_main.c, subr_prf.c ---- */
int	nmbclust = NMBCLUSTERS;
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
	void rnd_add_entropy(const void *, size_t);

	rnd_add_entropy(&v, sizeof(v));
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
extern struct timespec boottime_ts;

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
	kt_nanouptime(ts);
	ts->tv_sec += boottime_ts.tv_sec;
	ts->tv_nsec += boottime_ts.tv_nsec;
	if (ts->tv_nsec >= 1000000000) {
		ts->tv_nsec -= 1000000000;
		ts->tv_sec++;
	}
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
	TIMESPEC_TO_TIMEVAL(tv, &boottime_ts);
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
 * Every SMR reader runs under the giant lock and never sleeps inside its
 * read section, so whoever holds the giant lock sees no reader at all:
 * a grace period has always passed.  smr_call() still defers to a task,
 * because the caller may touch the object after queueing it.
 */
static struct smr_entry_list smr_pending = SIMPLEQ_HEAD_INITIALIZER(smr_pending);
static struct mutex smr_mtx = MUTEX_INITIALIZER(IPL_HIGH);
static void smr_dispatch(void *);
static struct task smr_task = TASK_INITIALIZER(smr_dispatch, NULL);

void
smr_read_enter(void)
{
}

void
smr_read_leave(void)
{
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
	/* grace period: see above.  Run queued callbacks on a flush. */
	if (expedite)
		smr_dispatch(NULL);
}

/* ---- cond(9) ---- */
void
cond_init(struct cond *c)
{
	c->c_wait = 1;
}

void
cond_wait(struct cond *c, const char *wmesg)
{
	while (__atomic_load_n(&c->c_wait, __ATOMIC_ACQUIRE))
		tsleep(c, PWAIT, wmesg, hz);
}

void
cond_signal_handler(void *arg)
{
	struct cond *c = arg;

	__atomic_store_n(&c->c_wait, 0, __ATOMIC_RELEASE);
	wakeup(c);
}

/*
 * ---- klist / knote ----
 * kqueue is not ported yet (kqueue(2) is ENOSYS), so no knote is ever
 * attached.  knote() is still the event hook the socket and interface
 * code calls on every state change: it wakes poll/select sleepers
 * (they sleep on selchan, which every wakeup() also wakes).
 */
extern int selchan;

void
klist_init(struct klist *klist, const struct klistops *ops, void *arg)
{
	SLIST_INIT(&klist->kl_list);
	klist->kl_ops = ops;
	klist->kl_arg = arg;
}

void
klist_init_mutex(struct klist *klist, struct mutex *mtx)
{
	klist_init(klist, NULL, mtx);
}

void
klist_init_rwlock(struct klist *klist, struct rwlock *rwl)
{
	klist_init(klist, NULL, rwl);
}

void
klist_free(struct klist *klist)
{
}

void
klist_insert(struct klist *klist, struct knote *kn)
{
}

void
klist_remove(struct klist *klist, struct knote *kn)
{
}

void
klist_insert_locked(struct klist *klist, struct knote *kn)
{
}

void
klist_remove_locked(struct klist *klist, struct knote *kn)
{
}

void
klist_invalidate(struct klist *klist)
{
}

void
knote(struct klist *klist, long hint)
{
	wakeup(&selchan);
}

void
knote_locked(struct klist *klist, long hint)
{
	wakeup(&selchan);
}

void
knote_assign(const struct kevent *kev, struct knote *kn)
{
}

void
knote_submit(struct knote *kn, struct kevent *kev)
{
}

/* ---- SIGIO (F_SETOWN/FIOASYNC delivery): not implemented yet ---- */
void
sigio_free(struct sigio_ref *sir)
{
}

void
sigio_copy(struct sigio_ref *dst, struct sigio_ref *src)
{
	sigio_init(dst);
}

void
sigio_getown(struct sigio_ref *sir, u_long cmd, caddr_t data)
{
	*(int *)data = 0;
}

int
sigio_setown(struct sigio_ref *sir, u_long cmd, caddr_t data)
{
	return 0;
}

void
pgsigio(struct sigio_ref *sir, int sig, int checkctty)
{
}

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
