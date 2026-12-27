/* A small sysctl: the nodes libc and the base utilities ask for. */
#include <sys/systm.h>
#include <sys/rwlock.h>
#include <sys/proc.h>
#include <sys/queue.h>
#include <sys/time.h>
#include <sys/sensors.h>
#include <sys/pledge.h>
#include <sys/msgbuf.h>
#include <sys/malloc.h>
#include <sys/time.h>
#include <sys/unoq_sysctl.h>
#include <sys/waitstat.h>
#include <sys/memstat.h>
#include <sys/buf.h>
#include <sys/disk.h>
#include <machine/cpu.h>
#include <machine/cpufunc.h>
#include <machine/intr.h>
#include <uvm/uvm_page.h>
#include <uvm/uvm_extern.h>
#include <uvm/uvmexp.h>
#include <uvm/uvm_swap.h>
#include <dev/ofw/openfirm.h>
#include <dev/qcom/qcom.h>

#define SYSARGS	struct proc *p, uint64_t *args, register_t *retval

#define CTL_KERN	1
#define CTL_VM		2
#define CTL_HW		6
#define CTL_NET		4	/* wave1-net */
#define KERN_FILE	73	/* wave1-net */
#define KERN_OSTYPE	1
#define KERN_OSRELEASE	2
#define KERN_OSREV	3
#define KERN_VERSION	4
#define KERN_MAXPROC	6
#define KERN_MAXFILES	7
#define KERN_ARGMAX	8
#define KERN_HOSTNAME	10
#define KERN_CLOCKRATE	12
#define KERN_INTRCNT	63
#define KERN_FORKSTAT	42
#define KERN_TTY	44
extern uint64_t	tk_nin, tk_nout;	/* tty.c */
#define KERN_NGROUPS	18
#define KERN_SAVED_IDS	20
#define KERN_BOOTTIME	21
#define KERN_DOMAINNAME	22
#define KERN_OSVERSION	27
#define KERN_ARND	37
#define KERN_MSGBUFSIZE	38
#define KERN_MSGBUF	48
#define KERN_SECURELVL	9
#define KERN_CPTIME	40
#define KERN_CPUSTATS	85
#define KERN_CPTIME2	71
#define KERN_MAXVNODES	5
#define KERN_HOSTID	11
#define KERN_POSIX1	17
#define KERN_JOB_CONTROL 19
#define KERN_MAXTHREAD	25
#define KERN_NTHREADS	26
#define KERN_SOMAXCONN	28
#define KERN_SOMINCONN	29
#define KERN_NOSUIDCOREDUMP 32
#define KERN_FSYNC	33
#define KERN_SYSVMSG	34
#define KERN_SYSVSEM	35
#define KERN_SYSVSHM	36
#define KERN_NPROCS	47
#define KERN_NFILES	56
#define KERN_WXABORT	74
#define KERN_MAXCLUSTERS 67
#define KERN_CONSDEV	75
#define VM_LOADAVG	2
#define HW_MACHINE	1
#define HW_MODEL	2
#define HW_NCPU		3
#define HW_BYTEORDER	4
#define HW_PHYSMEM	5
#define HW_USERMEM	6
#define HW_PAGESIZE	7
#define HW_PHYSMEM64	19
#define HW_USERMEM64	20
#define HW_NCPUONLINE	25
#define HW_DISKNAMES	8
#define HW_DISKSTATS	9
#define HW_SENSORS	11
#define HW_CPUSPEED	12
#define HW_SETPERF	13
#define HW_DISKCOUNT	10
#define HW_VENDOR	14
#define HW_PRODUCT	15
#define HW_NCPUFOUND	21
#define HW_SMT		24

#define OSRELEASE	"0.1"

static char	hostname[256] = "unoq";
static char	domainname[256];
static const char version[] = OSNAME " " OSRELEASE " (" KPROFILE ") #0: "
    __DATE__ " " __TIME__ "\n";

extern const char kern_buildid[];
void	arc4random_buf(void *, size_t);
int	sysctl_kern_proc(int *, u_int, void *, size_t *);
int	sysctl_proc_args(int *, u_int, void *, size_t *);

static int
out_data(void *uold, size_t *oldlen, const void *v, size_t len)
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

static int
out_int(void *uold, size_t *oldlen, int v)
{
	return out_data(uold, oldlen, &v, sizeof(v));
}

static int
out_str(void *uold, size_t *oldlen, const char *s)
{
	return out_data(uold, oldlen, s, strlen(s) + 1);
}

static int
rw_str(struct proc *p, void *uold, size_t *oldlen, void *unew, size_t newlen,
    char *buf, size_t bufsz)
{
	int err = out_str(uold, oldlen, buf);

	if (err == 0 && unew) {
		if ((err = suser(p)) != 0)
			return err;
		if (newlen >= bufsz)
			return EINVAL;
		if ((err = copyin(unew, buf, newlen)) != 0)
			return err;
		buf[newlen] = 0;
	}
	return err;
}

static int
do_sysctl(SYSARGS)
{
	int mib[8];
	u_int namelen = (u_int)args[1];
	void *uold = (void *)args[2];
	size_t *uoldlenp = (size_t *)args[3], oldlen = 0;
	void *unew = (void *)args[4];
	size_t newlen = (size_t)args[5];
	int err;

	if (namelen < 2 || namelen > nitems(mib))
		return EINVAL;
	if ((err = copyin((void *)args[0], mib, namelen * sizeof(int))) != 0)
		return err;
	if ((err = pledge_sysctl(p, (int)namelen, mib, unew)) != 0)
		return err;
	if (uoldlenp && (err = copyin(uoldlenp, &oldlen, sizeof(oldlen))))
		return err;

	size_t total, freep;
	uvm_page_stats(&total, &freep);

	switch (mib[0]) {
	case CTL_KERN:
		if (mib[1] == 66 /* KERN_PROC */) {
			err = sysctl_kern_proc(mib + 1, namelen - 1, uold, &oldlen);
			break;
		}
		if (mib[1] == KERN_FILE) {		/* wave1-net */
			int sysctl_file(int *, u_int, char *, size_t *,
			    struct proc *);
			err = sysctl_file(mib + 2, namelen - 2, uold, &oldlen, p);
			break;
		}
		if (mib[1] == 34 || mib[1] == 35 || mib[1] == 36 ||
		    mib[1] == 51 || mib[1] == 61 || mib[1] == 62) {
			/* wave1-ipc: kern.sysv*, sysvipc_info, sem/shminfo */
			int sysctl_sysvipc(int *, u_int, void *, size_t *);
			err = sysctl_sysvipc(mib + 1, namelen - 1, uold,
			    &oldlen);
			break;
		}
		if (mib[1] == KERN_FAULTPROF) {
			extern struct faultprof faultprof;
			int v = 0;
			if (unew != NULL && newlen > 0) {
				if (newlen != sizeof(v)) {
					err = EINVAL;
					break;
				}
				if ((err = suser(p)) != 0 ||
				    (err = copyin(unew, &v, sizeof(v))) != 0)
					break;
			}
			faultprof.fp_freq = READ_SPECIALREG(cntfrq_el0);
			if ((err = out_data(uold, &oldlen, &faultprof,
			    sizeof(faultprof))) != 0)
				break;
			if (unew != NULL && newlen > 0) {
				memset(&faultprof, 0, sizeof(faultprof));
				faultprof.fp_on = (uint64_t)v;
			}
			break;
		}
		if (mib[1] == KERN_WAITSTAT) {
			struct waitinfo *wi = malloc(sizeof(*wi), M_TEMP,
			    M_WAITOK);

			waitstat_get(wi);
			err = out_data(uold, &oldlen, wi, sizeof(*wi));
			free(wi, M_TEMP, sizeof(*wi));
			break;
		}
		if (mib[1] == KERN_INTRLOAD) {
			struct intrload il;
			size_t done = 0;

			for (int n = 0; err == 0 && intr_load(n, &il); n++) {
				if (uold != NULL) {
					if (done + sizeof(il) > oldlen)
						err = ENOMEM;
					else
						err = copyout(&il, (char *)uold +
						    done, sizeof(il));
				}
				done += sizeof(il);
			}
			oldlen = done;
			break;
		}
		if (mib[1] == KERN_KPREEMPT) {
			struct kpreemptinfo kp = { .kp_mode = kpreempt_mode };
			int v;

			if (unew != NULL) {
				if (newlen != sizeof(v)) {
					err = EINVAL;
					break;
				}
				if ((err = suser(p)) != 0 ||
				    (err = copyin(unew, &v, sizeof(v))) != 0)
					break;
				if (v < KPREEMPT_OFF || v > KPREEMPT_STRESS) {
					err = EINVAL;
					break;
				}
			}
			for (int i = 0; i < ncpus; i++) {
				kp.kp_count += cpu_info[i].ci_nkpreempt;
				kp.kp_moved += cpu_info[i].ci_nkmoved;
			}
			err = out_data(uold, &oldlen, &kp, sizeof(kp));
			if (err == 0 && unew != NULL)
				kpreempt_mode = v;
			break;
		}
		if (mib[1] == KERN_DEEPIDLE && unew == NULL) {
			struct deepidle di[MAXCPUS];

			for (int i = 0; i < ncpus; i++) {
				di[i].di_count = cpu_info[i].ci_ndeep;
				di[i].di_ns = cpu_info[i].ci_deepns;
			}
			err = out_data(uold, &oldlen, di, ncpus * sizeof(di[0]));
			break;
		}
		if (mib[1] == KERN_SCHED_BORE || mib[1] == KERN_HUGEFAULTS ||
		    mib[1] == KERN_DEEPIDLE) {
			extern int sched_bore, huge_faults_on;
			int *on = mib[1] == KERN_SCHED_BORE ? &sched_bore :
			    mib[1] == KERN_DEEPIDLE ? &deep_on :
			    &huge_faults_on;
			int v = 0;
			if (unew != NULL && newlen > 0) {
				if (newlen != sizeof(v)) {
					err = EINVAL;
					break;
				}
				if ((err = suser(p)) != 0 ||
				    (err = copyin(unew, &v, sizeof(v))) != 0)
					break;
				if (v != 0 && v != 1) {
					err = EINVAL;
					break;
				}
			}
			err = out_int(uold, &oldlen, *on);
			if (err == 0 && unew != NULL && newlen > 0)
				__atomic_store_n(on, v, __ATOMIC_RELAXED);
			break;
		}
		if (mib[1] == 55 /* KERN_PROC_ARGS */) {
			err = sysctl_proc_args(mib + 1, namelen - 1, uold, &oldlen);
			break;
		}
		if (mib[1] == KERN_UNOQ_MEMSTAT) {
			/* text report for kmemstat(8); mib[2]: MEMSTAT_ flags */
			size_t kl = 256 * 1024, n;
			char *kb;

			if (namelen > 2 && (mib[2] & MEMSTAT_DRAIN)) {
				if ((err = suser(p)) != 0)
					break;
				buf_drain();
			}
			kb = malloc(kl, M_TEMP, M_WAITOK);
			n = memstat_report(kb, kl, namelen > 2 ? mib[2] : 0);
			err = out_data(uold, &oldlen, kb, n + 1);
			free(kb, M_TEMP, kl);
			break;
		}
		switch (mib[1]) {
		case 23:	/* KERN_MAXPARTITIONS */
			err = out_int(uold, &oldlen, 16);
			break;
		case 24:	/* KERN_RAWPARTITION */
			err = out_int(uold, &oldlen, 2);	/* 'c' */
			break;
		case 46:	/* KERN_FSCALE */
			err = out_int(uold, &oldlen, 2048);
			break;
		case 45:	/* KERN_CCPU */
			err = out_int(uold, &oldlen, 1948);
			break;
		case KERN_OSTYPE:
			err = out_str(uold, &oldlen, OSNAME);
			break;
		case KERN_OSRELEASE:
			err = out_str(uold, &oldlen, OSRELEASE);
			break;
		case KERN_OSREV:
			err = out_int(uold, &oldlen, 202611);
			break;
		case KERN_VERSION:
			err = out_str(uold, &oldlen, version);
			break;
		case KERN_OSVERSION:
			err = out_str(uold, &oldlen, kern_buildid);
			break;
		case KERN_MAXPROC:
			err = out_int(uold, &oldlen, 1000);
			break;
		case KERN_MAXFILES:
			err = out_int(uold, &oldlen, 8192);
			break;
		case KERN_MAXCLUSTERS: {	/* read-only here */
			extern long nmbclust;
			err = out_int(uold, &oldlen, (int)nmbclust);
			break;
		}
		case KERN_ARGMAX:
			err = out_int(uold, &oldlen, 256 * 1024);
			break;
		case KERN_NGROUPS:
			err = out_int(uold, &oldlen, 16);
			break;
		case KERN_SAVED_IDS:
			err = out_int(uold, &oldlen, 1);
			break;
		case KERN_CPTIME: {	/* long[6], summed over CPUs */
			long t[6] = { 0 };

			for (int i = 0; i < ncpus; i++) {
				uint64_t c[6];

				cpu_times(i, c);
				for (int j = 0; j < 6; j++)
					t[j] += c[j];
			}
			err = out_data(uold, &oldlen, t, sizeof(t));
			break;
		}
		case KERN_CPTIME2: {	/* long[6] of one CPU */
			uint64_t t[6];

			if (namelen != 3 || mib[2] < 0 || mib[2] >= ncpus) {
				err = ENOENT;
				break;
			}
			cpu_times(mib[2], t);
			err = out_data(uold, &oldlen, t, sizeof(t));
			break;
		}
		case KERN_NPROCS: {
			struct process *pr;
			int n = 0;

			PROCTREE_LOCK();
			LIST_FOREACH(pr, &allprocess, ps_list)
				n++;
			PROCTREE_UNLOCK();
			err = out_int(uold, &oldlen, n);
			break;
		}
		case KERN_NTHREADS: {
			extern int nprocs;	/* of threads, in fact */
			err = out_int(uold, &oldlen, nprocs);
			break;
		}
		case KERN_MAXTHREAD:
			err = out_int(uold, &oldlen, 1000);
			break;
		case KERN_NFILES: {
			extern int numfiles;
			err = out_int(uold, &oldlen, numfiles);
			break;
		}
		case KERN_SOMAXCONN:
		case KERN_SOMINCONN: {
			extern int somaxconn, sominconn;
			err = out_int(uold, &oldlen, mib[1] == KERN_SOMAXCONN ?
			    somaxconn : sominconn);
			break;
		}
		case KERN_POSIX1:
			err = out_int(uold, &oldlen, 200809);
			break;
		case KERN_JOB_CONTROL:
		case KERN_FSYNC:
		case KERN_SYSVMSG:
		case KERN_SYSVSEM:
		case KERN_SYSVSHM:
		case KERN_NOSUIDCOREDUMP:
			err = out_int(uold, &oldlen, 1);
			break;
		case KERN_HOSTID:
		case KERN_WXABORT:
			err = out_int(uold, &oldlen, 0);
			break;
		case KERN_CPUSTATS: {	/* kern.cpustats.N: struct cpustats */
			struct { uint64_t cs_time[6]; uint64_t cs_flags; } cs;

			if (namelen != 3 || mib[2] < 0 || mib[2] >= ncpus) {
				err = ENOENT;
				break;
			}
			cpu_times(mib[2], cs.cs_time);
			cs.cs_flags = 1;	/* CPUSTATS_ONLINE */
			err = out_data(uold, &oldlen, &cs, sizeof(cs));
			break;
		}
		case KERN_SECURELVL: {
			/*
			 * As OpenBSD: root may raise it, only init lowers it.
			 * Above 0, gpio(4) pins not set up by rc are off
			 * limits (sys/dev/gpio/gpio.c).
			 */
			extern int securelevel;
			int lvl;

			err = out_int(uold, &oldlen, securelevel);
			if (err || unew == NULL)
				break;
			if (newlen != sizeof(int)) {
				err = EINVAL;
				break;
			}
			if ((err = suser(p)) != 0 ||
			    (err = copyin(unew, &lvl, sizeof(lvl))) != 0)
				break;
			if (lvl < securelevel && p->p_p->ps_pid != 1) {
				err = EPERM;
				break;
			}
			__atomic_store_n(&securelevel, lvl, __ATOMIC_RELAXED);
			break;
		}
		case KERN_HOSTNAME:
			err = rw_str(p, uold, &oldlen, unew, newlen, hostname,
			    sizeof(hostname));
			break;
		case KERN_DOMAINNAME:
			err = rw_str(p, uold, &oldlen, unew, newlen, domainname,
			    sizeof(domainname));
			break;
		case KERN_BOOTTIME: {
			struct timeval tv;

			microboottime(&tv);
			err = out_data(uold, &oldlen, &tv, sizeof(tv));
			break;
		}
		case KERN_INTRCNT: {	/* vmstat -i */
			char name[32];
			uint64_t cnt;
			int vector, num, n = namelen == 4 ? mib[3] : -1;

			num = intr_count(n, name, sizeof(name), &cnt, &vector);
			if (namelen == 3 && mib[2] == 1)	/* NUM */
				err = out_int(uold, &oldlen, num);
			else if (n < 0 || n >= num)
				err = ENOENT;
			else if (mib[2] == 2)			/* CNT */
				err = out_data(uold, &oldlen, &cnt,
				    sizeof(cnt));
			else if (mib[2] == 3)			/* NAME */
				err = out_str(uold, &oldlen, name);
			else if (mib[2] == 4 && vector >= 0)	/* VECTOR */
				err = out_int(uold, &oldlen, vector);
			else
				err = EOPNOTSUPP;
			break;
		}
		case KERN_TTY:		/* characters in, out (vmstat) */
			if (namelen != 3 || mib[2] < 1 || mib[2] > 2)
				err = EOPNOTSUPP;
			else
				err = out_data(uold, &oldlen, mib[2] == 1 ?
				    &tk_nin : &tk_nout, sizeof(tk_nin));
			break;
		case KERN_FORKSTAT:	/* vmstat -f */
			err = out_data(uold, &oldlen, &forkcnt,
			    sizeof(forkcnt));
			break;
		case KERN_CLOCKRATE: {
			struct { int hz, tick, stathz, profhz; } ci =
			    { hz, 1000000 / hz, hz, hz };
			err = out_data(uold, &oldlen, &ci, sizeof(ci));
			break;
		}
		case KERN_ARND: {
			char buf[256];
			size_t n = MIN(oldlen, sizeof(buf));
			arc4random_buf(buf, n);
			err = out_data(uold, &oldlen, buf, n);
			break;
		}
		case KERN_MSGBUFSIZE:
			err = out_int(uold, &oldlen, (int)msgbuf_len());
			break;
		case KERN_MSGBUF: {
			/* OpenBSD struct msgbuf header + text */
			size_t n = msgbuf_len();
			struct { long magic, bufx, bufr, bufs, lost; } h =
			    { 0x063061, (long)n, 0, (long)n, 0 };
			size_t need = sizeof(h) + n;
			if (uold == NULL) {
				oldlen = need;
				break;
			}
			if (oldlen < need) {
				oldlen = need;
				err = ENOMEM;
				break;
			}
			char *kb = malloc(n + 1, M_TEMP, M_WAITOK);
			msgbuf_read(kb, 0, n);
			err = copyout(&h, uold, sizeof(h));
			if (!err)
				err = copyout(kb, (char *)uold + sizeof(h), n);
			free(kb, M_TEMP, n + 1);
			oldlen = need;
			break;
		}
		case KERN_CONSDEV:
			err = out_int(uold, &oldlen, 0);
			break;
		default:
			err = EOPNOTSUPP;
		}
		break;
	case CTL_HW: {
		char model[64] = "unknown";
		OF_getprop(OF_peer(0), "model", model, sizeof(model));
		model[sizeof(model) - 1] = 0;
		switch (mib[1]) {
		case HW_MACHINE:
			err = out_str(uold, &oldlen, "arm64");
			break;
		case HW_MODEL:
			err = out_str(uold, &oldlen, model);
			break;
		case HW_NCPU:
		case HW_NCPUONLINE:
		case HW_NCPUFOUND:
			err = out_int(uold, &oldlen, ncpus);
			break;
		case HW_SMT:
			err = out_int(uold, &oldlen, 0);
			break;
		case HW_VENDOR:
			/* "Arduino UNO Q": the first word */
			for (char *c = model; *c; c++)
				if (*c == ' ' || *c == ',')
					*c = 0;
			err = out_str(uold, &oldlen, model);
			break;
		case HW_PRODUCT:
			err = out_str(uold, &oldlen, model);
			break;
		case HW_CPUSPEED: {
			int mhz = qccpufreq_mhz();

			err = mhz ? out_int(uold, &oldlen, mhz) : EOPNOTSUPP;
			break;
		}
		case HW_SETPERF: {
			int perf = qccpufreq_getperf();

			if (perf < 0) {
				err = EOPNOTSUPP;
				break;
			}
			err = out_int(uold, &oldlen, perf);
			if (err || unew == NULL)
				break;
			if (newlen != sizeof(perf))
				err = EINVAL;
			else if ((err = suser(p)) == 0 &&
			    (err = copyin(unew, &perf, sizeof(perf))) == 0)
				err = qccpufreq_setperf(perf);
			break;
		}
		case HW_DISKCOUNT:
			err = out_int(uold, &oldlen, disk_count());
			break;
		case HW_DISKNAMES: {
			char names[MAXDISKS * 32];

			disk_names(names, sizeof(names));
			err = out_str(uold, &oldlen, names);
			break;
		}
		case HW_SENSORS:
			/* ENOENT past the last one: btop counts up to it */
			if (namelen == 3) {
				struct sensordev sd;

				err = sensors_sysctl_dev(mib[2], &sd);
				if (err == 0)
					err = out_data(uold, &oldlen, &sd,
					    sizeof(sd));
			} else if (namelen == 5) {
				struct sensor sn;

				err = sensors_sysctl(mib[2], mib[3], mib[4],
				    &sn);
				if (err == 0)
					err = out_data(uold, &oldlen, &sn,
					    sizeof(sn));
			} else
				err = ENOTDIR;
			break;
		case HW_DISKSTATS: {
			struct diskstats *ds = malloc(MAXDISKS * sizeof(*ds),
			    M_TEMP, M_WAITOK);
			int n = disk_stats(ds, MAXDISKS);

			err = out_data(uold, &oldlen, ds, n * sizeof(*ds));
			free(ds, M_TEMP, MAXDISKS * sizeof(*ds));
			break;
		}
		case HW_BYTEORDER:
			err = out_int(uold, &oldlen, 1234);
			break;
		case HW_PAGESIZE:
			err = out_int(uold, &oldlen, PAGE_SIZE);
			break;
		case HW_PHYSMEM:
		case HW_USERMEM:
			err = out_int(uold, &oldlen, (int)MIN(ptoa(total),
			    0x7fffffff));
			break;
		case HW_PHYSMEM64: {
			int64_t v = ptoa(total);
			err = out_data(uold, &oldlen, &v, sizeof(v));
			break;
		}
		case HW_USERMEM64: {
			int64_t v = ptoa(freep);
			err = out_data(uold, &oldlen, &v, sizeof(v));
			break;
		}
		default:
			err = EOPNOTSUPP;
		}
		break;
	}
	case 7: {	/* CTL_MACHDEP: what the CPU can do, for libcrypto */
		uint64_t v;

		switch (mib[1]) {
		case 2: v = READ_SPECIALREG(id_aa64isar0_el1); break;
		case 3: v = READ_SPECIALREG(id_aa64isar1_el1); break;
		case 5: v = READ_SPECIALREG(id_aa64mmfr0_el1); break;
		case 6: v = READ_SPECIALREG(id_aa64mmfr1_el1); break;
		case 8: v = READ_SPECIALREG(id_aa64pfr0_el1); break;
		case 9: v = READ_SPECIALREG(id_aa64pfr1_el1); break;
		case 4: case 7: case 10: case 11: v = 0; break;
		default: v = 0; err = EOPNOTSUPP;
		}
		if (err == 0)
			err = out_data(uold, &oldlen, &v, sizeof(v));
		break;
	}
	case CTL_NET: {			/* wave1-net */
		int net_sysctl(int *, u_int, void *, size_t *, void *, size_t,
		    struct proc *);
		err = net_sysctl(mib + 1, namelen - 1, uold, &oldlen, unew,
		    newlen, p);
		break;
	}
	case 10:	/* CTL_VFS */
		/* vfs.generic.bcachestat (3): struct bcachestats, top(1) */
		if (namelen == 3 && mib[1] == 0 && mib[2] == 3) {
			int64_t bc[13];		/* struct bcachestats */
			void buf_bcstats(int64_t *, int64_t *, int64_t *);

			memset(bc, 0, sizeof(bc));
			buf_bcstats(&bc[0], &bc[1], &bc[2]);
			err = out_data(uold, &oldlen, bc, sizeof(bc));
		} else
			err = EOPNOTSUPP;
		break;
	case CTL_VM:
		if (mib[1] == 10 /* VM_MAXSLP */) {
			err = out_int(uold, &oldlen, 20);
		} else if (mib[1] == 3 /* VM_PSSTRINGS */) {
			/* the struct ps_strings exec put at the stack top */
			struct { void *val; } ps = { (void *)PS_STRINGS };
			err = out_data(uold, &oldlen, &ps, sizeof(ps));
		} else if (mib[1] == 4 /* VM_UVMEXP */) {
			struct uvmexp ux;
			extern int physmem;

			memset(&ux, 0, sizeof(ux));
			ux.pagesize = PAGE_SIZE;
			ux.pagemask = PAGE_MASK;
			ux.pageshift = PAGE_SHIFT;
			ux.npages = physmem;
			ux.free = (int)uvm_page_nfree();
			/*
			 * Wired: the buffer cache, as OpenBSD counts it (htop
			 * subtracts one from the other), and RAM that is not
			 * ours.  No queues: every other used page is active.
			 */
			int64_t nb, bpages, bdirty;
			void buf_bcstats(int64_t *, int64_t *, int64_t *);

			buf_bcstats(&nb, &bpages, &bdirty);
			ux.wired = (int)bpages + (physmem - (int)total);
			ux.active = MAX(ux.npages - ux.free - ux.wired, 0);
			uvm_swap_counts(&ux.swpages, &ux.swpginuse);
			for (int i = 0; i < ncpus; i++) {
				struct cpu_info *ci = &cpu_info[i];

				ux.faults += ci->ci_nfault;
				ux.traps += ci->ci_nfault + ci->ci_nsyscall;
				ux.intrs += ci->ci_nintr + ci->ci_nclock +
				    ci->ci_nipi;
				ux.swtch += ci->ci_nswtch;
				ux.syscalls += ci->ci_nsyscall;
			}
			ux.forks = forkcnt.cnt[0] + forkcnt.cnt[1] +
			    forkcnt.cnt[2];
			ux.forks_ppwait = forkcnt.cnt[1];
			ux.forks_sharevm = forkcnt.cnt[2];
			err = out_data(uold, &oldlen, &ux, sizeof(ux));
		} else if (mib[1] == 1 /* VM_METER */) {
			struct {		/* struct vmtotal */
				uint16_t rq, dw, pw, sl, sw;
				uint32_t vm, avm, rm, arm;
				uint32_t vmshr, avmshr, rmshr, armshr;
				uint32_t free;
			} vt;

			memset(&vt, 0, sizeof(vt));
			struct process *pr;
			struct proc *q;

			PROCTREE_LOCK();	/* vmstat's r and s */
			LIST_FOREACH(pr, &allprocess, ps_list) {
				if (pr->ps_flags & PS_SYSTEM)
					continue;
				mtx_enter(&pr->ps_mtx);
				TAILQ_FOREACH(q, &pr->ps_threads, p_thr_link)
					if (q->p_stat == SSLEEP)
						vt.sl++;
					else if (q->p_stat == SRUN ||
					    q->p_stat == SONPROC)
						vt.rq++;
				mtx_leave(&pr->ps_mtx);
			}
			PROCTREE_UNLOCK();
			vt.free = freep;
			vt.vm = vt.avm = vt.rm = vt.arm = total - freep;
			err = out_data(uold, &oldlen, &vt, sizeof(vt));
		} else if (mib[1] == VM_LOADAVG) {
			struct { uint32_t ldavg[3]; long fscale; } la =
			    { { sched_loadavg[0], sched_loadavg[1],
			    sched_loadavg[2] }, 2048 };
			err = out_data(uold, &oldlen, &la, sizeof(la));
		} else
			err = EOPNOTSUPP;
		break;
	default:
		err = EOPNOTSUPP;
	}
	if ((err == 0 || err == ENOMEM) && uoldlenp) {
		int e2 = copyout(&oldlen, uoldlenp, sizeof(oldlen));
		if (e2)
			err = e2;
	}
	return err;
}

/*
 * As OpenBSD's sysctl_lock: outermost, exclusive for a change, shared for
 * a read, so a reader never sees a half-written string or a value
 * between a check and its update.  The handlers take their subsystem's
 * own locks (NET_LOCK, PROCTREE_LOCK, ...) inside it.
 */
static struct rwlock sysctl_lock = RWLOCK_INITIALIZER("sysctl");

int
sys_sysctl(SYSARGS)
{
	int write = args[4] != 0 && args[5] != 0, err;

	if (write)
		rw_enter_write(&sysctl_lock);
	else
		rw_enter_read(&sysctl_lock);
	err = do_sysctl(p, args, retval);
	if (write)
		rw_exit_write(&sysctl_lock);
	else
		rw_exit_read(&sysctl_lock);
	return err;
}
