/*
 * Secondary CPUs: found in /cpus, started with PSCI CPU_ON, each gets
 * an idle thread and joins the shared run queue.  Every CPU runs kernel
 * code at once: each subsystem has its own locks (docs/nogiant.md).
 */
#include <sys/systm.h>
#include <sys/malloc.h>
#include <sys/proc.h>
#include <sys/lock.h>
#include <machine/bootinfo.h>
#include <machine/cpu.h>
#include <machine/cpufunc.h>
#include <machine/intr.h>
#include <machine/pmap.h>
#include <dev/ofw/fdt.h>
#include <dev/ofw/openfirm.h>
#include <uvm/uvm_extern.h>

extern uint64_t	mp_ttbr0, mp_ttbr1, mp_stack[MAXCPUS];
extern char	mpentry[], mpresume[];
extern struct bootinfo *bootinfo;
int		psci_cpu_on(uint64_t mpidr, paddr_t entry, uint64_t ctx);
void		agtimer_init_secondary(void);
void		gic_cpu_regs(void);
int		psci_uses_hvc(void);
int		cpu_powerdown(uint64_t, paddr_t, uint64_t, int);

static paddr_t
kva_to_pa(vaddr_t va)
{
	return bootinfo->bi_kern_pa + (va - KERNBASE);
}

/* First C code on a secondary CPU, on its idle thread's stack. */
void
cpu_start_secondary(int idx)
{
	struct cpu_info *ci = &cpu_info[idx];

	WRITE_SPECIALREG(tpidr_el1, ci);
	set_curproc(ci, ci->ci_idleproc);
	/* the identity map was only needed for the MMU switch */
	WRITE_SPECIALREG(tcr_el1, READ_SPECIALREG(tcr_el1) | (1ULL << 7));
	WRITE_SPECIALREG(ttbr0_el1, 0);
	isb();
	__asm volatile("tlbi vmalle1; dsb nsh; isb" ::: "memory");
	gic_init_secondary();
	agtimer_init_secondary();
	ci->ci_flags |= CPUF_RUNNING;
	__atomic_store_n(&ci->ci_running, 1, __ATOMIC_RELEASE);
	sched_idle();
}

/*
 * Deep idle.  The device tree names a PSCI state in which a core loses its
 * power, and how long it has to stay there to be worth it.  Waking a thread
 * there takes 0.11 ms on the UNO Q instead of 0.003, so only a CPU that has
 * been left alone for a while goes there (agtimer.c), and only when asked to
 * (deepidle): the idle board got no cooler from it.
 */
uint64_t	deep_after;
int		deep_on;
static uint32_t	deep_state;

static int
deep_state_cb(int node, void *arg)
{
	uint32_t st = OF_getpropint(node, "arm,psci-suspend-param", 0);
	uint64_t us = OF_getpropint(node, "min-residency-us", 0);

	/* bit 30: the context is lost, which is what mpresume is for */
	if (deep_state != 0 || !(st & (1U << 30)))
		return 0;
	deep_state = st;
	deep_after = MAX(4 * us, 5000) * 1000;
	deep_on = cmdline_get("deepidle") != NULL;
	printf("smp: idle state %#x, after %llu us%s\n", st, deep_after / 1000,
	    deep_on ? "" : ", off");
	return 1;
}

void
cpu_deep_idle(void)
{
	struct cpu_info *ci = curcpu();
	uint64_t t = nsecuptime();
	int r = cpu_powerdown(deep_state, kva_to_pa((vaddr_t)mpresume),
	    ci->ci_cpuid, psci_uses_hvc());

	if (r > 0) {
		gic_cpu_regs();
		ci->ci_regproc = NULL;	/* the FP registers are gone */
		ci->ci_ndeep++;
		ci->ci_deepns += nsecuptime() - t;
	} else if (r < 0) {
		/* not a state this firmware knows: never again */
		deep_after = 0;
		printf("cpu%d: firmware refuses idle state %#x\n",
		    ci->ci_cpuid, deep_state);
	}
}

static int
cpu_count_cb(int node, void *arg)
{
	char type[16] = "";

	OF_getprop(node, "device_type", type, sizeof(type));
	if (strcmp(type, "cpu") != 0)
		return 0;
	uint32_t cells[2];
	int ac = OF_getpropint(OF_parent(node), "#address-cells", 1);
	int len = OF_getpropintarray(node, "reg", cells, sizeof(cells));
	if (len < 4 * ac || ncpus >= MAXCPUS)
		return 0;
	uint64_t mpidr = ac == 2 ? ((uint64_t)cells[0] << 32 | cells[1]) :
	    cells[0];
	uint64_t self = READ_SPECIALREG(mpidr_el1) & 0xff00ffffffULL;
	if (mpidr == self)
		return 0;
	cpu_info[ncpus].ci_cpuid = ncpus;
	cpu_info[ncpus].ci_mpidr = mpidr;
	cpu_info[ncpus].ci_flags = CPUF_PRESENT;
	cpu_info[ncpus].ci_loadregs = 1;
	ncpus++;
	return 0;
}

void
cpu_boot_secondaries(void)
{
	int found;

	if (cmdline_get("nosmp"))
		return;
	fdt_foreach(NULL, cpu_count_cb, NULL);
	found = ncpus;
	if (found == 1)
		return;
	mp_ttbr0 = bootinfo->bi_ttbr0;
	mp_ttbr1 = bootinfo->bi_ttbr1;

	for (int i = 1; i < found; i++) {
		struct cpu_info *ci = &cpu_info[i];
		struct proc *p = thread_alloc();

		/* idle threads belong to process0 but are not on its list */
		p->p_p = &process0;
		p->p_flag = P_SYSTEM;
		p->p_stat = SONPROC;
		p->p_ucred = process0.ps_ucred;
		crhold(p->p_ucred);
		snprintf(p->p_name, sizeof(p->p_name), "idle%d", i);
		ci->ci_idleproc = p;
		ci->ci_curproc = p;
		mp_stack[i] = p->p_kstack + (PAGE_SIZE << 2) - 16;
		dcache_wb_poc((vaddr_t)&mp_ttbr0, sizeof(mp_ttbr0));
		dcache_wb_poc((vaddr_t)&mp_ttbr1, sizeof(mp_ttbr1));
		dcache_wb_poc((vaddr_t)&mp_stack[i], sizeof(mp_stack[i]));

		int err = psci_cpu_on(ci->ci_mpidr, kva_to_pa((vaddr_t)mpentry),
		    i);
		if (err != 0) {
			printf("cpu%d: PSCI CPU_ON failed (%d)\n", i, err);
			ci->ci_flags = 0;
			continue;
		}
		for (int t = 0; t < 1000000 &&
		    !__atomic_load_n(&ci->ci_running, __ATOMIC_ACQUIRE); t++)
			delay(1);
		if (ci->ci_running)
			printf("cpu%d: mpidr %#llx running\n", i, ci->ci_mpidr);
		else
			printf("cpu%d: mpidr %#llx did not come up\n", i,
			    ci->ci_mpidr);
	}
	int up = 1;
	for (int i = 1; i < found; i++)
		up += cpu_info[i].ci_running != 0;
	printf("smp: %d of %d CPUs running\n", up, found);
	fdt_foreach("arm,idle-state", deep_state_cb, NULL);
}
