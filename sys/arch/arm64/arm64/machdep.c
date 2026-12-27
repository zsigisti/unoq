/* Machine-dependent startup: from locore to main(). */
#include <sys/systm.h>
#include <sys/malloc.h>
#include <sys/msgbuf.h>
#include <machine/bootinfo.h>
#include <machine/cpufunc.h>
#include <machine/pmap.h>
#include <machine/intr.h>
#include <machine/cpu.h>
#include <dev/ofw/fdt.h>
#include <dev/ofw/openfirm.h>
#include <dev/uart/uart.h>
#include <uvm/uvm_page.h>
#include <sys/device.h>

struct cpu_info	cpu_info[MAXCPUS];
int		ncpus = 1;
struct bootinfo	*bootinfo;
char		boot_cmdline[BI_CMDLINE];
static int	panic_reboot = -1;	/* -1: default (reboot if no UART) */

void	psci_init(void);
void	agtimer_init(void);
void	main(void);
void	led_init(void);
void	led_panic(void);
extern char _end[];

/* key=value lookup in the boot command line */
const char *
cmdline_get(const char *key)
{
	size_t kl = strlen(key);

	for (const char *p = boot_cmdline; *p;) {
		while (*p == ' ')
			p++;
		if (strncmp(p, key, kl) == 0 && (p[kl] == '=' || p[kl] == ' ' ||
		    p[kl] == 0)) {
			/*
			 * The value is one word: callers strcmp() it, and
			 * "emmc=rw root=sd0a" must give "rw", not the rest of
			 * the line (that left the eMMC read-only under a
			 * read-write root).
			 */
			static char vals[8][64];
			static int next;
			char *v = vals[next++ % 8];
			size_t n = 0;
			if (p[kl] == '=')
				for (const char *q = p + kl + 1;
				    *q && *q != ' ' && n < sizeof(vals[0]) - 1; q++)
					v[n++] = *q;
			v[n] = 0;
			return v;
		}
		while (*p && *p != ' ')
			p++;
	}
	return NULL;
}

static void
setup_msgbuf(void)
{
	const char *v = cmdline_get("msgbuf");
	char *end;

	if (v == NULL)
		return;
	paddr_t pa = strtoul(v, &end, 0);
	size_t sz = (*end == ',') ? strtoul(end + 1, NULL, 0) : 0x100000;
	if (pa == 0 || sz < PAGE_SIZE)
		return;
	uvm_reserve(pa, sz);
	msgbuf_persist(pa, sz);
	printf("msgbuf: persistent at %#lx size %#zx\n", pa, sz);
}

/*
 * Keep firmware carve-outs (modem, TrustZone, hypervisor, ...) out of the
 * page pool even if the EFI memory map forgot them.
 */
static void
reserve_fdt_memory(uint64_t kpa, uint64_t ksize)
{
	int rm = OF_finddevice("/reserved-memory"), n = 0;
	int ac = OF_getpropint(rm, "#address-cells", 2);
	int sc = OF_getpropint(rm, "#size-cells", 2);

	if (rm == -1)
		return;
	for (int c = OF_child(rm); c; c = OF_peer(c)) {
		uint32_t cells[16];
		int len = OF_getpropintarray(c, "reg", cells, sizeof(cells));
		int per = ac + sc;
		for (int i = 0; per && i + per <= len / 4; i += per) {
			uint64_t a = 0, s = 0;
			for (int k = 0; k < ac; k++)
				a = (a << 32) | cells[i + k];
			for (int k = 0; k < sc; k++)
				s = (s << 32) | cells[i + ac + k];
			if (s && a < kpa + ksize && kpa < a + s) {
				char nm[32] = "?";
				OF_getprop(c, "name", nm, sizeof(nm));
				nm[sizeof(nm) - 1] = 0;
				printf("memory: WARNING: kernel image %#llx+%#llx "
				    "overlaps reserved %s %#llx+%#llx; firmware "
				    "may overwrite the kernel\n", kpa, ksize, nm,
				    a, s);
			}
			if (s) {
				uvm_reserve(a, s);
				n++;
			}
		}
	}
	if (n)
		printf("memory: %d reserved-memory regions kept out\n", n);
}

void
panic_halt(void)
{
	led_panic();
	if (panic_reboot) {
		printf("rebooting in 5 seconds\n");
		delay(5000000);
		cpu_reset();
	}
	printf("halted\n");
	for (;;)
		wfi();
}

void
initarm(paddr_t bi_pa)
{
	struct bootinfo *bi = (struct bootinfo *)PHYS_TO_DMAP(bi_pa);

	cpu_info[0].ci_cpuid = 0;
	cpu_info[0].ci_flags = CPUF_PRESENT | CPUF_RUNNING;
	cpu_info[0].ci_loadregs = 1;
	cpu_info[0].ci_mpidr = READ_SPECIALREG(mpidr_el1) & 0xff00ffffffULL;
	WRITE_SPECIALREG(tpidr_el1, &cpu_info[0]);
	set_curproc(&cpu_info[0], NULL);

	if (bi->bi_magic != BOOTINFO_MAGIC)
		for (;;)
			wfi();
	bootinfo = bi;
	strlcpy(boot_cmdline, bi->bi_cmdline, sizeof(boot_cmdline));

	pmap_bootstrap(bi);
	if (bi->bi_fdt_pa)
		fdt_init((void *)PHYS_TO_DMAP(bi->bi_fdt_pa));
	console_init();
	led_init();

	extern const char kern_buildid[];
	printf("\n%s %s booting on ", "unoq", kern_buildid);
	{
		char model[64] = "unknown";
		OF_getprop(OF_peer(0), "model", model, sizeof(model));
		model[sizeof(model) - 1] = 0;
		printf("%s\n", model);
	}
	printf("cmdline: %s\n", boot_cmdline);
	printf("entered at EL%llu, kernel at pa %#llx\n", bi->bi_entry_el,
	    bi->bi_kern_pa);

	/* keep the loader's pieces and the device tree out of the pool */
	uvm_reserve(bi->bi_kern_pa, bi->bi_kern_size);
	uvm_reserve(bi_pa, sizeof(*bi));
	if (bi->bi_fdt_pa)
		uvm_reserve(bi->bi_fdt_pa, bi->bi_fdt_size);
	{
		const char *v = cmdline_get("panic");
		if (v)
			panic_reboot = strcmp(v, "reboot") == 0;
	}
	setup_msgbuf();
	reserve_fdt_memory(bi->bi_kern_pa, bi->bi_kern_size);
	uvm_page_init(bi);
	{
		size_t total, nfree;
		uvm_page_stats(&total, &nfree);
		printf("memory: %zu MiB usable, %zu MiB free\n",
		    total >> 8, nfree >> 8);
	}
	if (panic_reboot == -1)
		panic_reboot = cmdline_get("msgbuf") != NULL;
	pmap_protect_kernel();

	psci_init();
	gic_init();
	agtimer_init();
	console_intr_init();
	autoconf();

	main();
}

void
ipi_handler(int ipi, struct trapframe *tf)
{
	switch (ipi) {
	case IPI_RESCHED:
		curcpu()->ci_want_resched = 1;
		break;
	case IPI_HALT:
		intr_disable();
		for (;;)
			wfi();
	}
}

/*
 * AT_HWCAP for programs (HWCAP_* in OpenBSD's machine/elf.h, Linux's
 * numbers).  The CPUs are all the same.
 */
uint64_t
cpu_hwcap(void)
{
	uint64_t isar0 = READ_SPECIALREG(id_aa64isar0_el1);
	uint64_t pfr0 = READ_SPECIALREG(id_aa64pfr0_el1), h = 0;

#define FIELD(r, s)	((r) >> (s) & 15)
	if (FIELD(pfr0, 16) != 15)
		h |= 0x1;			/* FP */
	if (FIELD(pfr0, 20) != 15)
		h |= 0x2;			/* ASIMD */
	if (FIELD(isar0, 4) >= 1)
		h |= 0x8;			/* AES */
	if (FIELD(isar0, 4) >= 2)
		h |= 0x10;			/* PMULL */
	if (FIELD(isar0, 8) >= 1)
		h |= 0x20;			/* SHA1 */
	if (FIELD(isar0, 12) >= 1)
		h |= 0x40;			/* SHA2 */
	if (FIELD(isar0, 16) >= 1)
		h |= 0x80;			/* CRC32 */
	if (FIELD(isar0, 20) >= 2)
		h |= 0x100;			/* ATOMICS */
#undef FIELD
	return h;
}
