#ifndef _MACHINE_CPUFUNC_H_
#define _MACHINE_CPUFUNC_H_
#include <sys/param.h>

#define READ_SPECIALREG(r) ({ uint64_t _v; \
	__asm volatile("mrs %0, " #r : "=r"(_v)); _v; })
#define WRITE_SPECIALREG(r, v) \
	__asm volatile("msr " #r ", %0" :: "r"((uint64_t)(v)))

static inline uint64_t
intr_disable(void)
{
	uint64_t daif = READ_SPECIALREG(daif);
	__asm volatile("msr daifset, #3" ::: "memory");
	return daif;
}

static inline void
intr_restore(uint64_t daif)
{
	WRITE_SPECIALREG(daif, daif);
}

/* when nobody wants to know how it was */
static inline void
intr_off(void)
{
	__asm volatile("msr daifset, #3" ::: "memory");
}

static inline void
intr_enable(void)
{
	__asm volatile("msr daifclr, #3" ::: "memory");
}

static inline void isb(void) { __asm volatile("isb" ::: "memory"); }
static inline void dsb_sy(void) { __asm volatile("dsb sy" ::: "memory"); }
static inline void dsb_ish(void) { __asm volatile("dsb ish" ::: "memory"); }
static inline void dmb_sy(void) { __asm volatile("dmb sy" ::: "memory"); }
static inline void wfi(void) { __asm volatile("wfi" ::: "memory"); }
static inline void wfe(void) { __asm volatile("wfe" ::: "memory"); }
static inline void sev(void) { __asm volatile("sev" ::: "memory"); }

static inline uint64_t
dcache_line(void)
{
	return 4ULL << ((READ_SPECIALREG(ctr_el0) >> 16) & 0xf);
}

static inline void
dcache_wb_poc(vaddr_t va, size_t len)
{
	uint64_t line = dcache_line(), end = va + len;
	for (va &= ~(line - 1); va < end; va += line)
		__asm volatile("dc cvac, %0" :: "r"(va) : "memory");
	dsb_sy();
}

static inline void
dcache_wbinv_poc(vaddr_t va, size_t len)
{
	uint64_t line = dcache_line(), end = va + len;
	for (va &= ~(line - 1); va < end; va += line)
		__asm volatile("dc civac, %0" :: "r"(va) : "memory");
	dsb_sy();
}

static inline void
dcache_inv_poc(vaddr_t va, size_t len)
{
	uint64_t line = dcache_line(), end = va + len;
	for (va &= ~(line - 1); va < end; va += line)
		__asm volatile("dc ivac, %0" :: "r"(va) : "memory");
	dsb_sy();
}

static inline void
icache_sync(void)
{
	__asm volatile("dsb ish; ic ialluis; dsb ish; isb" ::: "memory");
}

static inline int
cpu_number(void)
{
	uint64_t tp;
	__asm volatile("mrs %0, tpidr_el1" : "=r"(tp));
	return tp ? *(int *)tp : 0;	/* cpu_info->ci_cpuid first */
}

void	panic_halt(void) __attribute__((noreturn));
void	cpu_reset(void) __attribute__((noreturn));
void	cpu_stop_others(void);
void	cpu_poweroff(void) __attribute__((noreturn));

/* MMIO */
static inline uint32_t
mmio_read32(vaddr_t a)
{
	uint32_t v = *(volatile uint32_t *)a;
	__asm volatile("" ::: "memory");
	return v;
}
static inline void
mmio_write32(vaddr_t a, uint32_t v)
{
	__asm volatile("" ::: "memory");
	*(volatile uint32_t *)a = v;
}
static inline uint64_t
mmio_read64(vaddr_t a)
{
	uint64_t v = *(volatile uint64_t *)a;
	__asm volatile("" ::: "memory");
	return v;
}
static inline void
mmio_write64(vaddr_t a, uint64_t v)
{
	__asm volatile("" ::: "memory");
	*(volatile uint64_t *)a = v;
}
static inline uint8_t
mmio_read8(vaddr_t a)
{
	return *(volatile uint8_t *)a;
}
static inline void
mmio_write8(vaddr_t a, uint8_t v)
{
	*(volatile uint8_t *)a = v;
}
#endif
