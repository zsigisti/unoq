/*
 * wave1-net: the OpenBSD kernel environment the imported network stack
 * (sys/net, sys/netinet, uipc_*.c, sys_socket.c) expects, on top of
 * unoq's smaller headers.  Force-included (-include) for those files
 * only; headers missing from unoq come from sys/netcompat (-idirafter,
 * so a real header added to sys/sys later takes precedence).
 *
 * Per-process state that OpenBSD keeps in struct process goes through
 * the PROC_*() accessors below, backed by fields in a wave1-net block of
 * struct proc; the proc/process split redirects them in one place.
 */
#ifndef _SYS_NET_COMPAT_H_
#define _SYS_NET_COMPAT_H_

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/malloc.h>
#include <sys/queue.h>
#include <sys/proc.h>
#include <sys/filedesc.h>
#include <sys/file.h>
#include <machine/cpu.h>
#include <machine/intr.h>

#include <sys/limits.h>
#include <sys/task.h>
#include <sys/refcnt.h>
#include <sys/mutex.h>

/* ---- sys/param.h ---- */
#define SET(t, f)	((t) |= (f))
#define CLR(t, f)	((t) &= ~(f))
#define ISSET(t, f)	((t) & (f))
#ifndef NBBY
#define NBBY		8
#endif
#define setbit(a,i)	((a)[(i)>>3] |= 1<<((i)&(NBBY-1)))
#define clrbit(a,i)	((a)[(i)>>3] &= ~(1<<((i)&(NBBY-1))))
#define isset(a,i)	((a)[(i)>>3] & (1<<((i)&(NBBY-1))))
#define isclr(a,i)	(((a)[(i)>>3] & (1<<((i)&(NBBY-1)))) == 0)
#ifndef ALIGNBYTES
#define ALIGNBYTES	_ALIGNBYTES
#define ALIGN(p)	_ALIGN(p)
#define ALIGNED_POINTER(p,t) _ALIGNED_POINTER(p,t)
#endif
#ifndef MAXHOSTNAMELEN
#define MAXHOSTNAMELEN	256
#endif
#define CACHELINESIZE	64
#define NMBCLUSTERS	(16 * 1024)	/* hard limit on 2 KiB clusters */
#define MAXLOGNAME	32
#define MAXTSLP		(UINT64_MAX - 1)	/* *sleep_nsec() longest */
#define MALLOC_MAX	(65535 * PAGE_SIZE)	/* bpf: buffer size cap */
#define hzto(tv)	tvtohz(tv)

/* OpenBSD's min() is unsigned; unoq's param.h has an int one */
static inline u_int __obsd_min(u_int a, u_int b) { return a < b ? a : b; }
#define min(a, b)	__obsd_min((a), (b))
static inline u_int max(u_int a, u_int b) { return a > b ? a : b; }
static inline int imax(int a, int b) { return a > b ? a : b; }
static inline int imin(int a, int b) { return a < b ? a : b; }
static inline long lmax(long a, long b) { return a > b ? a : b; }
static inline long lmin(long a, long b) { return a < b ? a : b; }
static inline u_long ulmax(u_long a, u_long b) { return a > b ? a : b; }

/* ---- sys/malloc.h ---- */
#define M_CANFAIL	0x0004
#define M_PCB		4
#define M_RTABLE	5
#define M_IFADDR	9
#define M_IFGROUP	10
#define M_SYSCTL	11
#define M_COUNTERS	12
#define M_IOCTLOPS	14
#define M_IOV		19
#define M_SIGIO		40
#define M_PF		73
#define M_IPMOPTS	53
#define M_IPMADDR	54
#define M_IFMADDR	55
#define M_MRTABLE	56
#define M_XDATA		76
#define M_SYNCACHE	139
#define M_FILE		200
#define M_KEVENT	137
#define M_IP6OPT	123
#define M_IP6NDP	124
#define M_MBUF		201

/* ---- uvm: physical constraints; every unoq slab is contiguous ---- */
struct kmem_pa_mode;
extern const struct kmem_pa_mode kp_dma_contig, kp_mbuf_contig;

/* ---- sys/systm.h ---- */
extern int cold;
extern const char *panicstr;
extern int securelevel;
extern int db_active;
extern const char ostype[];
extern const char osrelease[];
extern int nowake;

#define KASSERTMSG(e, msg, ...) do { if (__predict_false(!(e)))	\
	panic("assertion \"%s\" failed: " msg, #e, ## __VA_ARGS__); } while (0)
#define KDASSERT(e)	((void)0)
#ifndef CTASSERT
#define CTASSERT(x)	_Static_assert((x), #x)
#endif

int	nullop(void *);
int	enodev(void);
int	eopnotsupp(void *);
void	*hashinit(int, int, int, u_long *);
void	hashfree(void *, int, int);
void	tablefull(const char *);
void	assertwaitok(void);
int	bcmp(const void *, const void *, size_t);
void	explicit_bzero(void *, size_t);
int	timingsafe_bcmp(const void *, const void *, size_t);
void	*memchr(const void *, int, size_t);
char	*strncpy(char *, const char *, size_t);
int	ffs(int);
int	fls(int);
int	flsl(long);
void	arc4random_buf(void *, size_t);
uint32_t arc4random(void);
uint32_t arc4random_uniform(uint32_t);
void	enqueue_randomness(unsigned int);
int	copyin32(const uint32_t *, uint32_t *);
void	uprintf(const char *, ...) __attribute__((format(printf, 1, 2)));
int	addlog(const char *, ...) __attribute__((format(printf, 1, 2)));
void	log(int, const char *, ...) __attribute__((format(printf, 2, 3)));

struct timeval;
struct timespec;
int	tvtohz(const struct timeval *);
int	tstohz(const struct timespec *);
void	getmicrotime(struct timeval *);
void	microtime(struct timeval *);
void	getmicrouptime(struct timeval *);
void	microuptime(struct timeval *);
void	getnanotime(struct timespec *);
void	nanotime(struct timespec *);
void	nanouptime(struct timespec *);
void	getnanouptime(struct timespec *);
time_t	getuptime(void);
time_t	gettime(void);
uint64_t getnsecuptime(void);
int	ratecheck(struct timeval *, const struct timeval *);
int	ppsratecheck(struct timeval *, int *, int);
#define time_second	gettime()
#define time_uptime	getuptime()

/* cond(9): one waiter, one signal */
struct cond {
	unsigned int	c_wait;
};
#define COND_INITIALIZER()	{ .c_wait = 1 }
void	cond_init(struct cond *);
void	cond_wait(struct cond *, const char *);
void	cond_signal_handler(void *);
static inline void cond_signal(struct cond *c) { cond_signal_handler(c); }

#define wakeup_n(c, n)	wakeup(c)
#define sleep_setup(c, p, w)	((void)0)

/* the network lock: a sleeping rwlock (sys/rwlock.h) */
#include <sys/rwlock.h>
extern struct rwlock netlock;
#define NET_LOCK()		do { rw_enter_write(&netlock); } while (0)
#define NET_UNLOCK()		do { rw_exit_write(&netlock); } while (0)
#define NET_LOCK_SHARED()	do { rw_enter_read(&netlock); } while (0)
#define NET_UNLOCK_SHARED()	do { rw_exit_read(&netlock); } while (0)
#define NET_ASSERT_UNLOCKED()	do {} while (0)
#define NET_ASSERT_LOCKED()	do {} while (0)
#define NET_ASSERT_LOCKED_EXCLUSIVE() do {} while (0)

#define RWL_DUPOK		0x01
#define RWL_NOWITNESS		0x02
#define RWL_IS_VNODE		0x04
#define DT_RWLOCK_IDX_NETLOCK	1
#define DT_RWLOCK_IDX_SOLOCK	2
#define DT_REFCNT_IDX_SYNCACHE	7
#define RWLOCK_INITIALIZER_TRACE(name, idx)	RWLOCK_INITIALIZER(name)
#define rw_init_flags_trace(rwl, name, flags, idx) rw_init_flags((rwl), (name), (flags))

extern int splassert_ctl;
void	splassert_fail(int, int, const char *);
extern int pdevinit_done;
/* -DQUEUE_MACRO_DEBUG: removed entries are poisoned, as DIAGNOSTIC
 * kernels do; OpenBSD asserts that and our KASSERT is always on */

/* giant lock; unoq has no MP-safe paths, everything runs under it */
#define KERNEL_ASSERT_LOCKED()	KASSERT(KERNEL_LOCKED())
#define KERNEL_ASSERT_UNLOCKED() do {} while (0)

/* ---- syscalls: OpenBSD's argument structs over unoq's args[] ---- */
#define SCARG(p, k)	((p)->k.le.datum)

/* ---- per-process state (see the wave1-net block in sys/proc.h) ---- */
#define PROC_PID(p)		((p)->p_p->ps_pid)
#define PROC_RTABLEID(p)	((p)->p_p->ps_rtableid)
#define PROC_FLAGS(p)		((p)->p_p->ps_flags)
#define PS_PLEDGE		0x00100000
#define PS_CHROOT		0x01000000

/* ---- files ---- */
#define FDUP_MAX_COUNT	(INT_MAX - 2 * MAXCPUS)
#define DTYPE_VMM	0x7fff		/* no such files on unoq */
struct file	*fd_getfile_ref(struct filedesc *, int);
int	getsock(struct proc *, int, struct file **);
typedef struct { int32_t val[2]; char fid[16]; } fhandle_t;	/* opaque here */
#ifndef IOV_MAX
#define IOV_MAX		1024
#endif

/* ---- signals ---- */
#define ptsignal(p, sig, t)	psignal((p), (sig))
struct sigio_ref;
void	pgsigio(struct sigio_ref *, int, int);

/* ---- pledge(2), ktrace(2): not enforced / not traced ---- */
#define pledge_socket(p, d, s)		0
#define pledge_sendit(p, to)		0
#define pledge_sockopt(p, s, l, o, n)	0
#define pledge_ioctl(p, c, f)		0
#define pledge_fail(p, e, c)		(e)
#define pledge_recvfd(p, fp)		0
#define pledge_sendfd(p, fp)		0
#define pledge_namei(p, n, o)		0
#define pledge_dns(p, a, b)		0
#define KTRPOINT(p, t)			0

extern int physmem;		/* pages of RAM (uvm_page.c); pf sizes limits by it */

/* the kernel doesn't preempt: long loops never get asked to yield */
#define sched_should_yield()	0
#define sched_pause(func)	do { } while (0)

#endif /* _SYS_NET_COMPAT_H_ */
