/*
 * Qualcomm Secure Channel Manager (qcom,scm): just enough to stop the
 * firmware's crash-dump ("download") mode, the way Linux's qcom_scm does
 * at probe (drivers/firmware/qcom/qcom_scm.c: qcom_scm_set_download_mode
 * + qcom_scm_disable_sdi) and again in qcom_scm_shutdown().
 *
 * SMC64, SiP owner, x0 = function id, x1 = arginfo (= number of value
 * arguments), x2.. = arguments, x6 = 0 (session id, ARM_SMCCC_QUIRK_QCOM_A6).
 * x0 returns the status (0 = ok), x1..x3 the results.
 *
 * Options: "scm=probe" only reads and logs; "dload" keeps dump mode on
 * (tools/sahara-dump.py then still gets the log after a reset).
 */
#include <sys/systm.h>
#include <sys/device.h>
#include <machine/cpufunc.h>
#include <dev/ofw/fdt.h>
#include <sys/mutex.h>
#include <machine/pmap.h>
#include <dev/ofw/openfirm.h>
#include <dev/qcom/qcom.h>

#define SMC64_SIP_FAST(svc, cmd) (0xc2000000u | ((svc) << 8) | (cmd))
#define SMC64_SIP_STD(svc, cmd)	 (0x42000000u | ((svc) << 8) | (cmd))

#define SVC_BOOT		0x01
#define  BOOT_SDI_CONFIG	0x09
#define  BOOT_SET_DLOAD_MODE	0x10
#define SVC_PIL			0x02
#define SVC_IO			0x05
#define  IO_READ		0x01
#define  IO_WRITE		0x02
#define SVC_MP			0x0c
#define  MP_ASSIGN		0x16
#define SVC_INFO		0x06
#define  INFO_IS_CALL_AVAIL	0x01

#define SCM_INTERRUPTED		1
#define DLOAD_MASK		(3u << 4)	/* QCOM_DLOAD_MASK, GENMASK(5,4) */

static uint64_t	dload_addr;		/* TCSR 0x3c0000 + 0x13000 on QCM2290 */
static int	scm_ok;

/* *a6: session in and out (ARM_SMCCC_QUIRK_QCOM_A6), 0 on a new call */
static int64_t
scm_smc(uint32_t fn, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
    uint64_t a5, uint64_t *a6, uint64_t res[3])
{
	register uint64_t x0 __asm("x0") = fn;
	register uint64_t x1 __asm("x1") = a1;
	register uint64_t x2 __asm("x2") = a2;
	register uint64_t x3 __asm("x3") = a3;
	register uint64_t x4 __asm("x4") = a4;
	register uint64_t x5 __asm("x5") = a5;
	register uint64_t x6 __asm("x6") = *a6;
	register uint64_t x7 __asm("x7") = 0;

	__asm volatile("smc #0"
	    : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5),
	      "+r"(x6), "+r"(x7)
	    :
	    : "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16",
	      "x17", "memory");
	*a6 = x6;
	if (res) {
		res[0] = x1;
		res[1] = x2;
		res[2] = x3;
	}
	return (int64_t)x0;
}

/* nargs value arguments in a[0..2]; arginfo is then just nargs. */
static int64_t
scm_call4(uint32_t fn, int nargs, uint64_t a0, uint64_t a1, uint64_t a2,
    uint64_t a3, uint64_t res[3])
{
	int64_t r;
	uint32_t f = fn;
	uint64_t a6 = 0;

	/*
	 * A yielding (STD) call may come back "interrupted": resume it with
	 * x0 = 1, the same arguments and the x6 it returned, as Linux's
	 * __scm_smc_do_quirk() does.
	 */
	do {
		r = scm_smc(f, nargs, a0, a1, a2, a3, &a6, res);
		f = SCM_INTERRUPTED;
	} while (r == SCM_INTERRUPTED && !(fn & 0x80000000u));
	return r;
}

static int64_t
scm_call(uint32_t fn, int nargs, uint64_t a0, uint64_t a1, uint64_t a2,
    uint64_t res[3])
{
	return scm_call4(fn, nargs, a0, a1, a2, 0, res);
}

static int
scm_available(uint32_t svc, uint32_t cmd)
{
	uint64_t res[3];

	if (scm_call(SMC64_SIP_FAST(SVC_INFO, INFO_IS_CALL_AVAIL), 1,
	    (2u << 24) | (svc << 8) | cmd, 0, 0, res) != 0)
		return -1;
	return res[0] == 1;
}

static int
scm_io_read(uint64_t addr, uint32_t *val)
{
	uint64_t res[3];
	int64_t r = scm_call(SMC64_SIP_FAST(SVC_IO, IO_READ), 1, addr, 0, 0,
	    res);

	if (r == 0)
		*val = (uint32_t)res[0];
	return (int)r;
}

static int
scm_io_write(uint64_t addr, uint32_t val)
{
	return (int)scm_call(SMC64_SIP_FAST(SVC_IO, IO_WRITE), 2, addr, val,
	    0, NULL);
}

/*
 * Turn crash-dump mode off: TCSR dload bits [5:4] = 0 (QCOM_DLOAD_NODUMP),
 * read-modify-write so no other bit of that register changes.  Safe to
 * call with interrupts off (fast calls only).
 */
void
qcscm_dload_off(void)
{
	uint32_t v;
	int r;

	if (!scm_ok || cmdline_get("dload"))
		return;
	if (dload_addr) {
		if ((r = scm_io_read(dload_addr, &v)) != 0) {
			printf("qcscm: dload read failed (%d)\n", r);
			return;
		}
		if ((v & DLOAD_MASK) == 0)
			return;
		r = scm_io_write(dload_addr, v & ~DLOAD_MASK);
		printf("qcscm: dload 0x%x -> 0x%x (%d)\n", v, v & ~DLOAD_MASK,
		    r);
	} else if (scm_available(SVC_BOOT, BOOT_SET_DLOAD_MODE) == 1) {
		r = (int)scm_call(SMC64_SIP_FAST(SVC_BOOT, BOOT_SET_DLOAD_MODE),
		    2, BOOT_SET_DLOAD_MODE, 0, 0, NULL);
		printf("qcscm: SET_DLOAD_MODE off (%d)\n", r);
	}
}

/*
 * Starting other processors with signed firmware (service 2).  arginfo:
 * the number of arguments, and two bits for each that is a buffer.
 */
int64_t
qcscm_pil(int cmd, int arginfo, uint64_t a0, uint64_t a1, uint64_t a2,
    uint64_t res[3])
{
	res[0] = res[1] = res[2] = 0;
	if (!scm_ok)
		return -1;
	return scm_call(SMC64_SIP_STD(SVC_PIL, cmd), arginfo, a0, a1, a2, res);
}

/*
 * Who may use a piece of memory (service 12, command 22): the owners so
 * far, and the ones from now on, all of them reading and writing.  With
 * more than four arguments, the fourth points to the rest.
 */
int64_t
qcscm_assign_mem(paddr_t pa, size_t len, const uint32_t *from, int nfrom,
    const uint32_t *to, int nto)
{
	static struct {
		uint64_t args[8];
		struct { uint64_t addr, size; } mem;
		uint32_t from[8] __aligned(64);
		struct { uint32_t vmid, perm; uint64_t ctx;
		    uint32_t ctx_size, unused; } to[8] __aligned(64);
	} q __aligned(PAGE_SIZE);
	static struct mutex mtx = MUTEX_INITIALIZER(0);
	uint64_t res[3] = { 0 };
	paddr_t qpa;
	int64_t r;

	if (!scm_ok || nfrom > 8 || nto > 8)
		return -1;
	mtx_enter(&mtx);
	memset(&q, 0, sizeof(q));
	pmap_kextract((vaddr_t)&q, &qpa);
#define PA(f)	(qpa + offsetof(__typeof__(q), f))
	q.mem.addr = pa;
	q.mem.size = len;
	for (int i = 0; i < nfrom; i++)
		q.from[i] = from[i];
	for (int i = 0; i < nto; i++) {
		q.to[i].vmid = to[i];
		q.to[i].perm = 6;	/* read 4, write 2 */
	}
	q.args[0] = nfrom * sizeof(q.from[0]);
	q.args[1] = PA(to);
	q.args[2] = nto * sizeof(q.to[0]);
	dcache_wbinv_poc((vaddr_t)&q, sizeof(q));
	/* seven arguments; the 1st, 3rd and 5th are buffers to read */
	r = scm_call4(SMC64_SIP_STD(SVC_MP, MP_ASSIGN), 7 | 1 << 4 | 1 << 8 |
	    1 << 12, PA(mem), sizeof(q.mem), PA(from), PA(args), res);
#undef PA
	mtx_leave(&mtx);
	return r ? r : (int64_t)res[0];
}

static int
qcscm_attach(struct device *self, struct fdt_attach_args *fa)
{
	uint32_t cells[2], v = 0;
	int node = fa->fa_node, probe = 0, r;
	const char *m = cmdline_get("scm");

	if (m && strcmp(m, "probe") == 0)
		probe = 1;
	if (OF_getpropintarray(node, "qcom,dload-mode", cells,
	    sizeof(cells)) == sizeof(cells)) {
		int tcsr = OF_getnodebyphandle(cells[0]);
		struct fdt_reg reg;

		if (tcsr > 0 && fdt_get_reg(fdt_node(tcsr), 0, &reg) == 0)
			dload_addr = reg.addr + cells[1];
	}
	printf("avail io_read %d io_write %d sdi %d dload %d, tcsr 0x%llx\n",
	    scm_available(SVC_IO, IO_READ), scm_available(SVC_IO, IO_WRITE),
	    scm_available(SVC_BOOT, BOOT_SDI_CONFIG),
	    scm_available(SVC_BOOT, BOOT_SET_DLOAD_MODE),
	    (unsigned long long)dload_addr);
	if (dload_addr) {
		r = scm_io_read(dload_addr, &v);
		printf("qcscm: dload reg 0x%x (%d), dump mode %s\n", v, r,
		    (v & DLOAD_MASK) ? "ON" : "off");
	}
	scm_ok = 1;
	if (probe || cmdline_get("dload"))
		return 0;
	{
		extern void (*cpu_reset_prepare)(void);
		cpu_reset_prepare = qcscm_dload_off;	/* as qcom_scm_shutdown() */
	}

	qcscm_dload_off();
	/* qcom_scm_disable_sdi(): arg0 1 = no watchdog debug, arg1 0 = no SDI */
	if (scm_available(SVC_BOOT, BOOT_SDI_CONFIG) == 1) {
		r = (int)scm_call(SMC64_SIP_STD(SVC_BOOT, BOOT_SDI_CONFIG), 2,
		    1, 0, 0, NULL);
		printf("qcscm: SDI/watchdog debug off (%d)\n", r);
	}
	return 0;
}

static const char *const qcscm_compat[] = { "qcom,scm", NULL };
static const struct cfdriver qcscm_cd = {
	/* order 1: after qcwdt, so a firmware call that never returns still
	   ends in a watchdog bite instead of a hang */
	"qcscm", qcscm_compat, sizeof(struct device), qcscm_attach, 0, 1, 0
};
DRIVER(qcscm_cd);
