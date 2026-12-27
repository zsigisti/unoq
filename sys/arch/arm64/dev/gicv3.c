/*
 * GICv3: distributor over MMIO, one redistributor per CPU, CPU interface
 * through ICC_* system registers.  All interrupts are Group 1 NS.
 * INTIDs: 0-15 SGI, 16-31 PPI, 32+ SPI.
 */
#include <sys/systm.h>
#include <sys/malloc.h>
#include <sys/unoq_sysctl.h>
#include <machine/intr.h>
#include <machine/cpufunc.h>
#include <machine/pmap.h>
#include <machine/frame.h>
#include <machine/cpu.h>
#include <dev/ofw/fdt.h>
#include <dev/ofw/openfirm.h>

#define GICD_CTLR	0x0000
#define  GICD_CTLR_ARE_NS	(1 << 4)
#define  GICD_CTLR_EnG1A	(1 << 1)
#define  GICD_CTLR_EnG1		(1 << 0)
#define  GICD_CTLR_RWP		(1U << 31)
#define GICD_TYPER	0x0004
#define GICD_IGROUPR(n)	(0x0080 + 4 * (n))
#define GICD_ISENABLER(n) (0x0100 + 4 * (n))
#define GICD_ICENABLER(n) (0x0180 + 4 * (n))
#define GICD_IPRIORITYR(n) (0x0400 + (n))
#define GICD_ICFGR(n)	(0x0c00 + 4 * (n))
#define GICD_IROUTER(n)	(0x6000 + 8 * (n))

#define GICR_CTLR	0x0000
#define GICR_TYPER	0x0008
#define  GICR_TYPER_LAST	(1 << 4)
#define GICR_WAKER	0x0014
#define  GICR_WAKER_PS		(1 << 1)
#define  GICR_WAKER_CA		(1 << 2)
#define GICR_SGI	0x10000		/* SGI_base frame */
#define GICR_IGROUPR0	(GICR_SGI + 0x0080)
#define GICR_ISENABLER0	(GICR_SGI + 0x0100)
#define GICR_ICENABLER0	(GICR_SGI + 0x0180)
#define GICR_IPRIORITYR(n) (GICR_SGI + 0x0400 + (n))
#define GICR_ICFGR1	(GICR_SGI + 0x0c04)

#define MAXIRQ		1024

struct ih {
	intr_handler_t	fn;
	void		*arg;
	const char	*name;
	uint64_t	count;
	uint64_t	time;		/* in fn, counter ticks */
};

static vaddr_t	gicd;
static vaddr_t	gicr_base;
static size_t	gicr_size, gicr_stride;
static vaddr_t	gicr[MAXCPUS];
static int	nirq;
static struct ih ihs[MAXIRQ];

static void
gicd_wait_rwp(void)
{
	while (mmio_read32(gicd + GICD_CTLR) & GICD_CTLR_RWP)
		;
}

static vaddr_t
gicr_find(uint64_t mpidr)
{
	uint64_t aff = ((mpidr >> 32) & 0xff) << 24 | (mpidr & 0xffffff);

	for (vaddr_t r = gicr_base; r < gicr_base + gicr_size;
	    r += gicr_stride) {
		uint64_t typer = mmio_read64(r + GICR_TYPER);
		if ((typer >> 32) == aff)
			return r;
		if (typer & GICR_TYPER_LAST)
			break;
	}
	return 0;
}

/* The CPU interface: system registers, gone after a power-down. */
void
gic_cpu_regs(void)
{
	uint64_t sre;

	__asm volatile("mrs %0, S3_0_C12_C12_5" : "=r"(sre));	/* ICC_SRE_EL1 */
	sre |= 1;
	__asm volatile("msr S3_0_C12_C12_5, %0; isb" :: "r"(sre));
	__asm volatile("msr S3_0_C4_C6_0, %0" :: "r"(0xf0ULL));	/* ICC_PMR */
	__asm volatile("msr S3_0_C12_C12_3, %0" :: "r"(0ULL));	/* ICC_BPR1 */
	__asm volatile("msr S3_0_C12_C12_4, %0" :: "r"(0ULL));	/* ICC_CTLR: EOImode 0 */
	__asm volatile("msr S3_0_C12_C12_7, %0; isb" :: "r"(1ULL)); /* IGRPEN1 */
}

static void
gic_cpu_setup(void)
{
	uint64_t mpidr = READ_SPECIALREG(mpidr_el1);
	int cpu = cpu_number();
	vaddr_t r = gicr_find(mpidr);

	if (r == 0)
		panic("gicv3: no redistributor for mpidr %llx", mpidr);
	gicr[cpu] = r;

	/* wake the redistributor */
	mmio_write32(r + GICR_WAKER,
	    mmio_read32(r + GICR_WAKER) & ~GICR_WAKER_PS);
	while (mmio_read32(r + GICR_WAKER) & GICR_WAKER_CA)
		;

	mmio_write32(r + GICR_IGROUPR0, 0xffffffff);
	for (int i = 0; i < 32; i += 4)
		mmio_write32(r + GICR_IPRIORITYR(i), 0xa0a0a0a0);
	mmio_write32(r + GICR_ICENABLER0, 0xffff0000);	/* PPIs off */
	mmio_write32(r + GICR_ISENABLER0, 0x0000ffff);	/* SGIs on */
	gic_cpu_regs();
}

void
gic_init(void)
{
	struct fdt_reg reg;
	int node;
	void *n;

	node = fdt_find_compatible("arm,gic-v3");
	if (node <= 0)
		panic("no GICv3 in the device tree");
	n = fdt_node(node);
	if (fdt_get_reg(n, 0, &reg))
		panic("gicv3: no distributor reg");
	gicd = pmap_mapdev(reg.addr, reg.size);
	if (fdt_get_reg(n, 1, &reg))
		panic("gicv3: no redistributor reg");
	gicr_base = pmap_mapdev(reg.addr, reg.size);
	gicr_size = reg.size;
	gicr_stride = OF_getpropint64(node, "redistributor-stride", 0);
	if (gicr_stride == 0)
		gicr_stride = 0x20000;	/* RD + SGI frames */

	nirq = 32 * ((mmio_read32(gicd + GICD_TYPER) & 0x1f) + 1);
	printf("gic0: gicd_ctlr %#x before init\n", mmio_read32(gicd + GICD_CTLR));
	if (nirq > MAXIRQ)
		nirq = MAXIRQ;

	mmio_write32(gicd + GICD_CTLR, 0);
	gicd_wait_rwp();
	for (int i = 32; i < nirq; i += 32) {
		mmio_write32(gicd + GICD_IGROUPR(i / 32), 0xffffffff);
		mmio_write32(gicd + GICD_ICENABLER(i / 32), 0xffffffff);
	}
	for (int i = 32; i < nirq; i += 4)
		mmio_write32(gicd + GICD_IPRIORITYR(i), 0xa0a0a0a0);
	for (int i = 32; i < nirq; i++)
		mmio_write64(gicd + GICD_IROUTER(i),
		    READ_SPECIALREG(mpidr_el1) & 0xff00ffffffULL);
	/*
	 * With GICD_CTLR.DS=0 (secure firmware owns the GIC, as on the UNO
	 * Q) the Non-secure view has EnableGrp1 at bit 0; with DS=1 it is
	 * EnableGrp1A at bit 1.  Set both, as Linux does.
	 */
	mmio_write32(gicd + GICD_CTLR, GICD_CTLR_ARE_NS | GICD_CTLR_EnG1A |
	    GICD_CTLR_EnG1);
	gicd_wait_rwp();

	gic_cpu_setup();
	printf("gic0: GICv3, %d interrupts, gicd_ctlr %#x\n", nirq,
	    mmio_read32(gicd + GICD_CTLR));
}

void
gic_init_secondary(void)
{
	gic_cpu_setup();
}

static void
set_trigger(int irq, int type)
{
	vaddr_t reg;
	int shift = (irq % 16) * 2 + 1;
	uint32_t v;

	if (irq < 16)
		return;
	reg = irq < 32 ? gicr[cpu_number()] + GICR_ICFGR1 :
	    gicd + GICD_ICFGR(irq / 16);
	v = mmio_read32(reg);
	if (type == IST_EDGE)
		v |= 1U << shift;
	else
		v &= ~(1U << shift);
	mmio_write32(reg, v);
}

void
intr_enable_irq(int irq)
{
	if (irq < 32) {
		/* PPIs/SGIs are banked: enable on every CPU that asks */
		mmio_write32(gicr[cpu_number()] + GICR_ISENABLER0, 1U << irq);
	} else {
		mmio_write32(gicd + GICD_ISENABLER(irq / 32),
		    1U << (irq % 32));
	}
}

void
intr_disable_irq(int irq)
{
	if (irq < 32)
		mmio_write32(gicr[cpu_number()] + GICR_ICENABLER0, 1U << irq);
	else
		mmio_write32(gicd + GICD_ICENABLER(irq / 32),
		    1U << (irq % 32));
}

void *
intr_establish(int irq, int type, intr_handler_t fn, void *arg,
    const char *name)
{
	if (irq < 0 || irq >= MAXIRQ)
		return NULL;
	ihs[irq].fn = fn;
	ihs[irq].arg = arg;
	ihs[irq].name = name;
	set_trigger(irq, type);
	intr_enable_irq(irq);
	return &ihs[irq];
}

void
intr_send_ipi(int cpu, int ipi)
{
	uint64_t mpidr = cpu_info[cpu].ci_mpidr;
	uint64_t v = ((uint64_t)ipi << 24) |
	    (((mpidr >> 8) & 0xff) << 16) |		/* aff1 */
	    (((mpidr >> 16) & 0xff) << 32) |		/* aff2 */
	    (((mpidr >> 32) & 0xff) << 48) |		/* aff3 */
	    (1ULL << (mpidr & 0xf));			/* target list */
	dsb_ish();
	__asm volatile("msr S3_0_C12_C11_5, %0; isb" :: "r"(v)); /* ICC_SGI1R */
}

void
intr_dispatch(struct trapframe *tf)
{
	struct cpu_info *ci = curcpu();

	uint64_t t0, t = READ_SPECIALREG(cntvct_el0), start = t;

	ci->ci_idepth++;
	for (;;) {
		uint64_t iar;
		__asm volatile("mrs %0, S3_0_C12_C12_0" : "=r"(iar)); /* IAR1 */
		int irq = (int)(iar & 0xffffff);
		if (irq >= 1020)
			break;
		if (irq < MAXIRQ && ihs[irq].fn) {
			if (irq < 32)
				ci->ci_nclock++;	/* the only PPIs */
			else
				ci->ci_nintr++;
			ihs[irq].count++;
			ihs[irq].fn(ihs[irq].arg, tf);
			t0 = t;
			t = READ_SPECIALREG(cntvct_el0);
			if (irq >= 32)
				ihs[irq].time += t - t0;
		} else if (irq >= 16) {
			printf("gic: stray interrupt %d\n", irq);
			intr_disable_irq(irq);
		} else {
			ci->ci_nipi++;
			ipi_handler(irq, tf);
		}
		__asm volatile("msr S3_0_C12_C12_1, %0; isb" :: "r"(iar)); /* EOIR1 */
	}
	ci->ci_idepth--;
	ci->ci_intrtime += READ_SPECIALREG(cntvct_el0) - start;
}

/*
 * The clock can't interrupt a handler, so no tick ever finds one running.
 * Instead a tick counts as interrupt time whenever another tick's worth of
 * it has come together.
 */
int
intr_tick(struct cpu_info *ci)
{
	uint64_t tick = READ_SPECIALREG(cntfrq_el0) / hz;

	if (ci->ci_intrtime - ci->ci_intrticked < tick)
		return 0;
	ci->ci_intrticked += tick;
	return 1;
}

/* kern.1008: the n-th device interrupt; 0 if there is none */
int
intr_load(int n, struct intrload *il)
{
	uint64_t f = READ_SPECIALREG(cntfrq_el0);

	for (int i = 32; i < MAXIRQ; i++)
		if (ihs[i].fn != NULL && n-- == 0) {
			memset(il, 0, sizeof(*il));
			strlcpy(il->il_name, ihs[i].name ? ihs[i].name : "?",
			    sizeof(il->il_name));
			il->il_irq = i;
			il->il_count = ihs[i].count;
			il->il_ns = ihs[i].time / f * 1000000000 +
			    ihs[i].time % f * 1000000000 / f;
			return 1;
		}
	return 0;
}

/* Handlers run with interrupts off, so a thread is never in one. */
int
in_interrupt(void)
{
	uint64_t s = intr_disable();
	int in = curcpu()->ci_idepth != 0;

	intr_restore(s);
	return in;
}

/* interrupts = <type num flags> for GIC: type 0 SPI, 1 PPI */
int
fdt_intr_decode(int node, int idx, int *type)
{
	uint32_t cells[64];
	int n = OF_getpropintarray(node, "interrupts", cells, sizeof(cells));

	if (n < (int)(3 * 4 * (idx + 1)))
		return -1;
	uint32_t *c = &cells[3 * idx];
	if (type)
		*type = (c[2] & 0x3) ? IST_EDGE : IST_LEVEL;
	return c[0] == 1 ? (int)c[1] + 16 : (int)c[1] + 32;
}

/*
 * kern.intrcnt: the clock and the IPIs of each CPU, then the devices.
 * Returns the number of entries; fills in the n-th if there is one.
 */
int
intr_count(int n, char *name, size_t len, uint64_t *cnt, int *vector)
{
	int k = 2 * ncpus;

	if (n >= 0 && n < k) {
		struct cpu_info *ci = &cpu_info[n / 2];

		snprintf(name, len, "%s/cpu%d", n & 1 ? "ipi" : "clock",
		    n / 2);
		*cnt = n & 1 ? ci->ci_nipi : ci->ci_nclock;
		*vector = -1;
	}
	for (int i = 32; i < MAXIRQ; i++)
		if (ihs[i].fn != NULL && k++ == n) {
			snprintf(name, len, "%s", ihs[i].name ? ihs[i].name :
			    "?");
			*cnt = ihs[i].count;
			*vector = i;
		}
	return k;
}

/* Diagnostic: the GIC and timer state as this CPU sees it. */
void
gic_dump(void)
{
	vaddr_t r = gicr[cpu_number()];
	uint64_t pmr, grpen, sre, ctl, pctl;

	__asm volatile("mrs %0, S3_0_C4_C6_0" : "=r"(pmr));
	__asm volatile("mrs %0, S3_0_C12_C12_7" : "=r"(grpen));
	__asm volatile("mrs %0, S3_0_C12_C12_5" : "=r"(sre));
	ctl = READ_SPECIALREG(cntv_ctl_el0);
	pctl = READ_SPECIALREG(cntp_ctl_el0);
	printf("gic: gicd_ctlr %#x gicr_waker %#x\n",
	    mmio_read32(gicd + GICD_CTLR), mmio_read32(r + GICR_WAKER));
	printf("gic: ppi group %#x enable %#x pending %#x active %#x\n",
	    mmio_read32(r + GICR_IGROUPR0), mmio_read32(r + GICR_ISENABLER0),
	    mmio_read32(r + GICR_SGI + 0x200), mmio_read32(r + GICR_SGI + 0x300));
	printf("gic: prio[16..19] %#x prio[24..27] %#x icfgr1 %#x\n",
	    mmio_read32(r + GICR_IPRIORITYR(16)),
	    mmio_read32(r + GICR_IPRIORITYR(24)), mmio_read32(r + GICR_ICFGR1));
	printf("gic: icc_pmr %#llx igrpen1 %#llx sre %#llx daif %#llx\n",
	    pmr, grpen, sre, READ_SPECIALREG(daif));
	printf("timer: cntv_ctl %#llx cntp_ctl %#llx currentel %#llx\n", ctl,
	    pctl, READ_SPECIALREG(CurrentEL) >> 2);
}
