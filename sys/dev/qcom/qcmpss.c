/*
 * The modem processor of the QCM2290 (qcom,qcm2290-mpss-pas): a Hexagon
 * DSP that also runs the Wi-Fi firmware.  MIT license, see LICENSE.
 *
 * /dev/mpss takes the firmware image (cat modem.mbn > /dev/mpss): on close
 * its segments go to the memory reserved for it, TrustZone checks the
 * signature and starts the processor.  Reading the device tells how it is
 * doing.  What it says comes through SMEM, memory all processors share:
 * a partition per pair of them, and in it numbered items.  SMP2P is an
 * item in each direction with named 32-bit words.  SMEM's layout and the
 * SMP2P structure follow OpenBSD's qcsmem.c and qcsmptp.c.
 *
 * Opt-in: boot option "mpss".
 */
#include <sys/systm.h>
#include <sys/conf.h>
#include <sys/device.h>
#include <sys/fcntl.h>
#include <sys/mpssio.h>
#include <sys/poll.h>
#include <sys/proc.h>
#include <sys/rwlock.h>
#include <sys/uio.h>
#include <sys/vnode.h>
#include <machine/cpufunc.h>
#include <machine/pmap.h>
#include <dev/ofw/fdt.h>
#include <dev/ofw/openfirm.h>
#include <dev/qcom/qcom.h>
#include <dev/qcom/qcmpss.h>
#include "wlan.h"
#if NWLAN > 0
int	wcn_start(const uint8_t *);
void	wcn_stop(int);
int	wcn_crash(void);
int	wcn_stuck(void);
#else
#define wcn_start(m)	ENXIO
#define wcn_stop(w)	((void)(w))
#define wcn_crash()	ENXIO
#define wcn_stuck()	0
#endif

#define PAS_MODEM		4
#define PIL_INIT_IMAGE		0x01	/* TrustZone's calls */
#define PIL_MEM_SETUP		0x02
#define PIL_AUTH_AND_RESET	0x05
#define PIL_SHUTDOWN		0x06
#define PIL_IS_SUPPORTED	0x07

#define HOST_AP			0
#define HOST_MODEM		1
#define HOST_ALL		0xfffe
#define SMEM_CRASH_REASON	421
#define SMP2P_FROM_MODEM	435	/* the device tree has inbound first */
#define SMP2P_TO_MODEM		428
#define IPC_SMP2P_MODEM		14	/* bit in the APCS doorbell register */
#define APCS_IPC_OFF		8

/* bits in the modem's "slave-kernel" word */
#define S_FATAL			(1 << 0)
#define S_READY			(1 << 1)
#define S_HANDOVER		(1 << 2)
#define S_STOP_ACK		(1 << 3)

#define M_STOP			(1 << 0)	/* in our "master-kernel" */

#define RPM_RES_RWCX		0x78637772	/* "rwcx", the core supply */
#define RPM_KEY_VLVL		0x6c766c76	/* "vlvl" */
#define RPM_LEVEL_TURBO		384
#define RPM_CLK_CE		0x6563		/* "ce", the crypto engine */
#define RPM_KEY_KHZ		0x007a484b
#define RPM_CLK_MISC		0x306b6c63	/* "clk0" */
#define RPM_KEY_ENAB		0x62616e45	/* "Enab" */

struct elf32_ehdr {
	uint8_t	 ident[16];
	uint16_t type, machine;
	uint32_t version, entry, phoff, shoff, flags;
	uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
};
struct elf32_phdr {
	uint32_t type, offset, vaddr, paddr, filesz, memsz, flags, align;
};
#define PF_KIND(f)		((f) >> 24 & 7)
#define KIND_HASH		2

struct smem_part {		/* "$PRT" */
	uint32_t magic;
	uint16_t host0, host1;
	uint32_t size, free_uncached, free_cached, reserved[3];
};
struct smem_entry {
	uint16_t canary, item;
	uint32_t size;
	uint16_t pad_data, pad_hdr;
	uint32_t reserved;
};
struct smp2p {
	uint32_t magic, version_features;
	uint16_t local, remote, total, valid;
	uint32_t flags;
	struct { char name[16]; uint32_t value; } e[16];
};
#define SMP2P_MAGIC		0x504d5324	/* "$SMP" */
#define F_RESTART_ACK		1		/* feature */
#define RESTART_DONE		1		/* flags */
#define RESTART_ACK		2

static struct {
	int		node;
	paddr_t		pa;		/* the reserved memory */
	size_t		size;
	volatile uint8_t *mem;
	vaddr_t		smem, ipc, hwlock;
	size_t		smem_size;
	volatile struct smem_part *part; /* shared with the modem */
	volatile struct smem_part *global; /* with everybody */
	uint64_t	t0;		/* when it was started */
	volatile struct smp2p *in, *out;
	size_t		got;		/* bytes of the image so far */
	size_t		stage;		/* where in mem they wait */
	int		started, open;
	uint32_t	seen;		/* last "slave-kernel" word */
	uint32_t	names;		/* entries already reported */
	int		crashed;
	u_int		looks;		/* since it was started */
} mp;
static struct rwlock mpss_lock = RWLOCK_INITIALIZER("mpss");
/* what smp2p_look() works on, against starting over */
static struct rwlock look_lock = RWLOCK_INITIALIZER("mpsslook");

/* must be in one piece, for TrustZone */
static uint8_t metadata[32768] __attribute__((aligned(PAGE_SIZE)));

/* --- shared memory --- */

/* the other processors allocate, too; hardware lock 3 is SMEM's */
static int
smem_lock(void)
{
	for (int i = 0; i < 10000; i++) {
		mmio_write32(mp.hwlock, 1);
		if (mmio_read32(mp.hwlock) == 1)
			return 0;
		delay(10);
	}
	return ETIMEDOUT;
}

static void
smem_unlock(void)
{
	__asm volatile("dsb sy" ::: "memory");
	mmio_write32(mp.hwlock, 0);
}

static volatile void *
smem_get(volatile struct smem_part *part, int item, uint32_t *size)
{
	volatile uint8_t *p = (volatile uint8_t *)(part + 1),
	    *base = (volatile uint8_t *)part;
	uint32_t end = part->free_uncached, total = part->size;

	if (end > total)
		return NULL;
	while (p + sizeof(struct smem_entry) <= base + end) {
		volatile struct smem_entry *e = (volatile void *)p;

		if (e->canary != 0xa5a5 || e->size > total ||
		    e->pad_data > e->size)
			return NULL;
		p += sizeof(*e) + e->pad_hdr;
		if (p + e->size > base + total)
			return NULL;
		if (e->item == item) {
			if (size)
				*size = e->size - e->pad_data;
			return p;
		}
		p += e->size;
	}
	/* cached items grow down from the end, their headers behind them */
	p = base + total - 64;
	while (p > base + part->free_cached && p > base + end) {
		volatile struct smem_entry *e = (volatile void *)p;

		if (e->canary != 0xa5a5 || e->size > (size_t)(p - base) ||
		    e->pad_data > e->size)
			return NULL;
		if (e->item == item) {
			if (size)
				*size = e->size - e->pad_data;
			return p - e->size;
		}
		if ((size_t)(p - base) < e->size + 64)
			return NULL;
		p -= e->size + 64;
	}
	return NULL;
}

static volatile void *
smem_alloc(int item, uint32_t size)
{
	volatile void *p;

	if (smem_lock() != 0) {
		printf("mpss: SMEM stays locked\n");
		return NULL;
	}
	if ((p = smem_get(mp.part, item, NULL)) == NULL) {
		uint32_t at = mp.part->free_uncached, n = roundup(size, 8);
		volatile struct smem_entry *e =
		    (volatile void *)((volatile uint8_t *)mp.part + at);

		if (at + sizeof(*e) + n <= mp.part->free_cached) {
			p = e + 1;
			for (uint32_t i = 0; i < n; i += 4)
				*(volatile uint32_t *)((volatile uint8_t *)p +
				    i) = 0;
			e->canary = 0xa5a5;
			e->item = (uint16_t)item;
			e->size = n;
			e->pad_data = (uint16_t)(n - size);
			e->pad_hdr = 0;
			__asm volatile("dsb sy" ::: "memory");
			mp.part->free_uncached = at + sizeof(*e) + n;
		}
	}
	smem_unlock();
	return p;
}

volatile void *
mpss_smem_get(int item, uint32_t *size)
{
	return smem_get(mp.part, item, size);
}

volatile void *
mpss_smem_alloc(int item, uint32_t size)
{
	return smem_alloc(item, size);
}

void
mpss_doorbell(int bit)
{
	mmio_write32(mp.ipc, 1U << bit);
}

static int
smem_init(int node)
{
	struct { uint32_t offset, size, flags; uint16_t h0, h1;
	    uint32_t cacheline, reserved[7]; } *e;
	volatile uint32_t *toc;
	struct fdt_reg reg, lock;
	uint32_t hw[2];
	int mutex;

	if (fdt_get_reg(fdt_node(node), 0, &reg) ||
	    OF_getpropintarray(node, "hwlocks", hw, sizeof(hw)) != 8 ||
	    (mutex = OF_getnodebyphandle(hw[0])) <= 0 ||
	    fdt_get_reg(fdt_node(mutex), 0, &lock))
		return ENXIO;
	printf("mpss: SMEM at %#llx, lock %u at %#llx\n",
	    (unsigned long long)reg.addr, hw[1], (unsigned long long)lock.addr);
	mp.smem = pmap_mapdev_attr(reg.addr, reg.size, PMAP_CACHE_NC);
	mp.smem_size = reg.size;
	mp.hwlock = pmap_mapdev(lock.addr + hw[1] * 0x1000, 4);
	toc = (volatile uint32_t *)(mp.smem + reg.size - PAGE_SIZE);
	if (toc[0] != 0x434f5424 || toc[1] != 1 || toc[2] > 80) { /* "$TOC" */
		printf("mpss: SMEM without partitions (%#x %u)\n", toc[0],
		    toc[1]);
		return ENXIO;
	}
	e = (void *)(mp.smem + reg.size - PAGE_SIZE + 32);
	for (uint32_t i = 0; i < toc[2]; i++) {
		volatile struct smem_part *p;

		int all = e[i].h0 == HOST_ALL && e[i].h1 == HOST_ALL;

		if (e[i].offset == 0 || e[i].size == 0 || !(all ||
		    (e[i].h0 == HOST_AP && e[i].h1 == HOST_MODEM) ||
		    (e[i].h1 == HOST_AP && e[i].h0 == HOST_MODEM)))
			continue;
		p = (volatile void *)(mp.smem + e[i].offset);
		if (e[i].offset > reg.size || e[i].size > reg.size -
		    e[i].offset || p->magic != 0x54525024 ||	/* "$PRT" */
		    p->size != e[i].size)
			continue;
		if (all)
			mp.global = p;
		else
			mp.part = p;
		printf("mpss: SMEM partition %u KiB, %u used%s\n",
		    p->size / 1024, p->free_uncached, all ? ", global" : "");
	}
	if (mp.part)
		return 0;
	printf("mpss: no SMEM partition for the modem\n");
	return ENXIO;
}

/* --- SMP2P --- */

static int
smp2p_init(void)
{
	static const char *const names[] = { "master-kernel", "ipa" };
	volatile struct smp2p *o;

	if (mp.out != NULL)		/* it finds ours as it was */
		return 0;
	if ((o = smem_alloc(SMP2P_TO_MODEM, sizeof(*o))) == NULL)
		return ENOMEM;
	o->version_features = 0;	/* until all of it is there */
	o->magic = SMP2P_MAGIC;
	o->local = HOST_AP;
	o->remote = HOST_MODEM;
	o->total = 16;
	o->flags = 0;
	for (int i = 0; i < 2; i++) {
		for (int k = 0; k < 16; k++)
			o->e[i].name[k] = k < (int)strlen(names[i]) ?
			    names[i][k] : 0;
		o->e[i].value = 0;
	}
	o->valid = 2;
	__asm volatile("dsb sy" ::: "memory");
	o->version_features = 1 | F_RESTART_ACK << 8;
	__asm volatile("dsb sy" ::: "memory");
	mmio_write32(mp.ipc, 1U << IPC_SMP2P_MODEM);
	mp.out = o;
	return 0;
}

static void
crash_reason(void)
{
	uint32_t n = 0;
	volatile char *p = mp.global ? smem_get(mp.global,
	    SMEM_CRASH_REASON, &n) : NULL;
	char b[128];
	uint32_t i;

	for (i = 0; p && i < n && i < sizeof(b) - 1 && p[i]; i++)
		b[i] = p[i] < ' ' ? ' ' : p[i];
	b[p ? i : 0] = 0;
	printf("mpss: the modem crashed after %llu ms: %s\n",
	    (unsigned long long)(nsecuptime() - mp.t0) / 1000000,
	    b[0] ? b : "no reason given");
}

/* look at what the modem has written; true when something changed */
static int
smp2p_look(void)
{
	int news = 0;

	if (mp.in == NULL) {
		uint32_t n;
		volatile struct smp2p *p = smem_get(mp.part,
		    SMP2P_FROM_MODEM, &n);

		if (p == NULL || n < sizeof(*p) || p->magic != SMP2P_MAGIC ||
		    (p->version_features & 0xff) != 1)
			return 0;
		mp.in = p;
		printf("mpss: the modem talks: SMP2P version %u, %u words\n",
		    p->version_features & 0xff, p->valid);
		news = 1;
	}
	/* it wants to know that we saw it restart */
	if ((mp.in->version_features >> 8 & F_RESTART_ACK) &&
	    !(mp.in->flags & RESTART_DONE) != !(mp.out->flags & RESTART_ACK)) {
		mp.out->flags ^= RESTART_ACK;
		__asm volatile("dsb sy" ::: "memory");
		mmio_write32(mp.ipc, 1U << IPC_SMP2P_MODEM);
	}
	for (int i = 0; i < mp.in->valid && i < 16; i++) {
		char name[17];
		uint32_t v = mp.in->e[i].value;

		for (int k = 0; k < 16; k++)
			name[k] = mp.in->e[i].name[k];
		name[16] = 0;
		if (!(mp.names & 1U << i)) {
			mp.names |= 1U << i;
			printf("mpss: word \"%s\" = %#x\n", name, v);
			news = 1;
		}
		if (strcmp(name, "slave-kernel") == 0 && v != mp.seen) {
			printf("mpss: state %#x%s%s%s%s\n", v,
			    v & S_FATAL ? " fatal" : "",
			    v & S_READY ? " ready" : "",
			    v & S_HANDOVER ? " handover" : "",
			    v & S_STOP_ACK ? " stopped" : "");
			if ((v & S_FATAL) && !mp.crashed) {
				mp.crashed = 1;
				crash_reason();
			}
			mp.seen = v;
			news = 1;
		}
	}
	return news;
}

/* for finding out why it does not start: what is in the shared memory */
static void
smem_list(void)
{
	volatile uint8_t *p = (volatile uint8_t *)(mp.part + 1),
	    *end = (volatile uint8_t *)mp.part + mp.part->free_uncached;

	printf("mpss: SMEM %u used, %u cached, items", mp.part->free_uncached,
	    mp.part->size - mp.part->free_cached);
	for (int n = 0; p + sizeof(struct smem_entry) <= end && n < 64; n++) {
		volatile struct smem_entry *e = (volatile void *)p;

		if (e->canary != 0xa5a5 || e->size > mp.part->size)
			break;
		printf(" %u:%u", e->item, e->size);
		p += sizeof(*e) + e->pad_hdr + e->size;
	}
	printf("\n");
}

static void
mpss_watch(void *arg)
{
	int crashed;

	for (;;) {
		rw_enter_write(&look_lock);
		crashed = mp.crashed;
		if (mp.started)
			smp2p_look();
		crashed = mp.crashed && !crashed;
		rw_exit_write(&look_lock);
		if (crashed) {
			/* modemd(8) hears of it and starts everything again */
			wcn_stop(0);
			glink_stop();
		}
		/* closely while it starts, then now and then */
		tsleep_nsec(&mp, 0, "mpss", mp.looks++ < 1000 ? 10000000ULL :
		    500000000ULL);
	}
}

/*
 * The processor off, so that it can be started again: TrustZone stops it and
 * gives its memory back to us.  The RPM must hear of it, or the whole chip
 * stands still when the modem starts again.  mpss_lock held.
 */
static int
mpss_stop(void)
{
	volatile char *why;
	uint64_t res[3];
	int64_t r;

	wcn_stop(1);			/* off its registers and rings */
	if (!mp.crashed) {
		/* ask first: it may be writing its settings */
		mp.out->e[0].value |= M_STOP;
		__asm volatile("dsb sy" ::: "memory");
		mmio_write32(mp.ipc, 1U << IPC_SMP2P_MODEM);
		mp.looks = 0;
		wakeup(&mp);
		for (int i = 0; i < 100 && !(mp.seen & (S_STOP_ACK | S_FATAL));
		    i++)
			tsleep_nsec(&mp.seen, 0, "mpssdown", 50000000ULL);
		if (!(mp.seen & S_STOP_ACK))
			printf("mpss: the modem doesn't stop by itself\n");
	}
	glink_stop();
	rw_enter_write(&look_lock);
	r = qcscm_pil(PIL_SHUTDOWN, 1, PAS_MODEM, 0, 0, res);
	printf("mpss: stop: %lld, %llu\n", (long long)r,
	    (unsigned long long)res[0]);
	if (r == 0 && res[0] == 0) {
		qcrpm_gone("mpss");
		/* what the last run has left, or it would count for the next */
		for (int i = 0; mp.in != NULL && i < 16; i++)
			mp.in->e[i].value = 0;
		why = mp.global ? smem_get(mp.global, SMEM_CRASH_REASON,
		    NULL) : NULL;
		if (why != NULL)
			*why = 0;
		mp.out->e[0].value &= ~(uint32_t)M_STOP;
		__asm volatile("dsb sy" ::: "memory");
		mp.in = NULL;
		mp.seen = mp.names = 0;
		mp.started = mp.crashed = 0;
	}
	rw_exit_write(&look_lock);
	return mp.started ? EIO : 0;
}

/* --- start --- */

static int
mpss_boot(void)
{
	volatile uint8_t *img = mp.mem + mp.stage;
	struct elf32_ehdr eh;
	struct elf32_phdr ph[64];
	uint32_t hash = 0, heads, meta, kv[2];
	uint64_t end = 0, res[3];
	paddr_t mpa;
	int64_t r;
	static int watched;

	if (mp.got < sizeof(eh))
		return EINVAL;
	memcpy(&eh, (const void *)img, sizeof(eh));
	if (memcmp(eh.ident, "\177ELF\1", 5) || eh.machine != 164 ||
	    eh.phentsize != sizeof(ph[0]) || eh.phnum < 2 || eh.phnum > 64 ||
	    eh.phoff != sizeof(eh)) {
		printf("mpss: that is no firmware for this processor\n");
		return ENOEXEC;
	}
	heads = sizeof(eh) + eh.phnum * sizeof(ph[0]);
	if (mp.got < heads)
		return ENOEXEC;
	memcpy(ph, (const void *)(img + sizeof(eh)),
	    eh.phnum * sizeof(ph[0]));
	for (int i = 0; i < eh.phnum; i++) {
		/* an empty one may point past the end of the file */
		if (ph[i].filesz && (ph[i].filesz > mp.got ||
		    ph[i].offset > mp.got - ph[i].filesz)) {
			printf("mpss: the image is cut off in segment %d\n", i);
			return ENOEXEC;
		}
		if (PF_KIND(ph[i].flags) == KIND_HASH) {
			hash = (uint32_t)i;
			continue;
		}
		if (ph[i].type != 1 || ph[i].memsz == 0)
			continue;
		if (ph[i].filesz > ph[i].memsz || ph[i].paddr < mp.pa ||
		    (uint64_t)ph[i].paddr + ph[i].memsz > mp.pa + mp.size) {
			printf("mpss: segment %d is outside its memory\n", i);
			return ENOEXEC;
		}
		if (ph[i].filesz && ph[i].paddr - mp.pa + ph[i].filesz >
		    mp.stage)
			return EFBIG;
		if (ph[i].paddr - mp.pa + ph[i].memsz > end)
			end = ph[i].paddr - mp.pa + ph[i].memsz;
	}
	meta = heads + ph[hash].filesz;
	if (hash == 0 || meta > sizeof(metadata)) {
		printf("mpss: no signature in the image\n");
		return ENOEXEC;
	}
	/* which processors TrustZone says it starts; the check below decides */
	printf("mpss: TrustZone knows processors");
	for (uint64_t id = 0; id < 48; id++)
		if (qcscm_pil(PIL_IS_SUPPORTED, 1, id, 0, 0, res) == 0 &&
		    res[0] == 1)
			printf(" %d", (int)id);
	printf("\n");
	/* it uses the crypto engine, whose clock is ours to turn on */
	kv[0] = RPM_KEY_KHZ;
	kv[1] = 2147483;
	if ((r = qcrpm_write(RPM_CLK_CE, 0, kv, 1)) != 0)
		printf("mpss: crypto clock: %lld\n", (long long)r);
	memcpy(metadata, (const void *)img, heads);
	memcpy(metadata + heads, (const void *)(img + ph[hash].offset),
	    ph[hash].filesz);
	dcache_wbinv_poc((vaddr_t)metadata, sizeof(metadata));
	pmap_kextract((vaddr_t)metadata, &mpa);
	/* two arguments, the second a buffer to read and write */
	r = qcscm_pil(PIL_INIT_IMAGE, 2 | 2 << 6, PAS_MODEM, mpa, 0, res);
	printf("mpss: signature check: %lld, %llu\n", (long long)r,
	    (unsigned long long)res[0]);
	if (r != 0 || res[0] != 0)
		return EAUTH;
	r = qcscm_pil(PIL_MEM_SETUP, 3, PAS_MODEM, mp.pa, end, res);
	if (r != 0 || res[0] != 0) {
		printf("mpss: memory set-up: %lld, %llu\n", (long long)r,
		    (unsigned long long)res[0]);
		return EIO;
	}
	for (int i = 0; i < eh.phnum; i++) {
		volatile uint8_t *to = mp.mem + (ph[i].paddr - mp.pa);

		if (ph[i].type != 1 || PF_KIND(ph[i].flags) == KIND_HASH ||
		    ph[i].memsz == 0 || ph[i].filesz == 0)
			continue;
		memcpy((void *)to, (const void *)(img + ph[i].offset),
		    ph[i].filesz);
		memset((void *)(to + ph[i].filesz), 0,
		    ph[i].memsz - ph[i].filesz);
	}
	/* those without contents last: the image waits inside one of them */
	for (int i = 0; i < eh.phnum; i++)
		if (ph[i].type == 1 && PF_KIND(ph[i].flags) != KIND_HASH &&
		    ph[i].filesz == 0)
			memset((void *)(mp.mem + (ph[i].paddr - mp.pa)), 0,
			    ph[i].memsz);
	__asm volatile("dsb sy" ::: "memory");

	kv[0] = RPM_KEY_ENAB;	/* the crystal, until it votes itself */
	kv[1] = 1;
	if ((r = qcrpm_write(RPM_CLK_MISC, 0, kv, 1)) != 0)
		printf("mpss: crystal: %lld\n", (long long)r);
	kv[0] = RPM_KEY_VLVL;
	kv[1] = RPM_LEVEL_TURBO;
	if ((r = qcrpm_write(RPM_RES_RWCX, 0, kv, 1)) != 0)
		printf("mpss: core supply vote failed (%lld)\n", (long long)r);
	if (smp2p_init() != 0 || glink_prepare() != 0)
		return ENOMEM;
	r = qcscm_pil(PIL_AUTH_AND_RESET, 1, PAS_MODEM, 0, 0, res);
	printf("mpss: start: %lld, %llu\n", (long long)r,
	    (unsigned long long)res[0]);
	if (r != 0 || res[0] != 0)
		return EIO;
	mp.t0 = nsecuptime();
	mp.looks = 0;
	mp.started = 1;
	if (!watched++)
		kthread_create(mpss_watch, NULL, "mpss");
	wakeup(&mp);
	/* "ready" takes a second or so */
	for (int i = 0; i < 100 && !(mp.seen & (S_READY | S_FATAL)); i++)
		tsleep_nsec(&mp.seen, 0, "mpssup", 100000000ULL);
	if (mp.seen & S_READY)
		glink_start();
	else
		smem_list();
	return mp.seen & S_FATAL ? EIO : mp.seen & S_READY ? 0 : ETIMEDOUT;
}

/* --- /dev/mpss --- */

static int
mpss_setup(void)
{
	struct fdt_reg reg, apcs;
	int mem, smem = fdt_find_compatible("qcom,smem"),
	    ap = fdt_find_compatible("qcom,qcm2290-apcs-hmss-global");

	if (mp.mem != NULL)
		return 0;
	mem = OF_getnodebyphandle(OF_getpropint(mp.node, "memory-region", 0));
	if (mem <= 0 || fdt_get_reg(fdt_node(mem), 0, &reg) || smem <= 0 ||
	    ap <= 0 || fdt_get_reg(fdt_node(ap), 0, &apcs)) {
		printf("mpss: device tree incomplete (%d %d %d)\n", mem, smem,
		    ap);
		return ENXIO;
	}
	if (reg.size < 0x4000000)
		return ENXIO;
	if (mp.ipc == 0)
		mp.ipc = pmap_mapdev(apcs.addr, apcs.size) + APCS_IPC_OFF;
	if (mp.part == NULL && smem_init(smem) != 0)
		return ENXIO;
	mp.pa = reg.addr;
	mp.size = reg.size;
	mp.stage = 0x3000000;
	printf("mpss0: modem processor, %zu MiB at %#llx\n", mp.size >> 20,
	    (unsigned long long)mp.pa);
	mp.mem = (volatile uint8_t *)pmap_mapdev_attr(reg.addr, reg.size,
	    PMAP_CACHE_NC);
	return 0;
}

static int
mpssopen(dev_t dev, int flag, struct proc *p)
{
	int error = 0;

	if (minor(dev) == 1)
		return qrtr_open();
	if (minor(dev) == 2)
		return rmtfs_open();
	if (minor(dev) == 3)
		return 0;
	if (minor(dev) != 0)
		return ENXIO;
	rw_enter_write(&mpss_lock);
	error = mpss_setup();
	if (error || !(flag & FWRITE))
		;
	else if (mp.open || (mp.started && !mp.crashed) ||
	    (mp.started && (error = mpss_stop()) != 0))
		error = error ? error : EBUSY;
	else {
		mp.open = 1;
		mp.got = 0;
	}
	rw_exit_write(&mpss_lock);
	return error;
}

static int
mpssclose(dev_t dev, int flag, struct proc *p)
{
	int error = 0;

	if (minor(dev) == 1)
		qrtr_close();
	if (minor(dev) != 0 || !(flag & FWRITE))
		return 0;
	rw_enter_write(&mpss_lock);
	if (mp.got > 0 && !mp.started) {
		printf("mpss: %zu bytes of firmware\n", mp.got);
		error = mpss_boot();
		if (error)
			printf("mpss: not started (error %d)\n", error);
		if (error && mp.started)
			mpss_stop();	/* so that it can be tried again */
	}
	mp.open = 0;
	rw_exit_write(&mpss_lock);
	return error;
}

static int
mpsswrite(dev_t dev, struct uio *uio, int ioflag)
{
	int error = 0;

	if (minor(dev) == 3) {
		uint8_t mac[6];

		if (uio->uio_resid != sizeof(mac))
			return EINVAL;
		if ((error = uiomove(mac, sizeof(mac), uio)) != 0)
			return error;
		return wcn_start(mac);
	}
	if (minor(dev) != 0)
		return minor(dev) == 1 ? qrtr_write(uio) : rmtfs_rw(uio);
	rw_enter_write(&mpss_lock);
	if (mp.started)
		error = EBUSY;
	while (error == 0 && uio->uio_resid > 0) {
		uint8_t b[1024];
		size_t n = MIN(uio->uio_resid, sizeof(b));

		if (n > mp.size - mp.stage - mp.got) {
			error = EFBIG;
			break;
		}
		if ((error = uiomove(b, n, uio)) != 0)
			break;
		memcpy((void *)(mp.mem + mp.stage + mp.got), b, n);
		mp.got += n;
	}
	rw_exit_write(&mpss_lock);
	return error;
}

static int
mpssread(dev_t dev, struct uio *uio, int ioflag)
{
	char b[160];
	int n;

	if (minor(dev) == 3)
		return 0;
	if (minor(dev) != 0)
		return minor(dev) == 1 ? qrtr_read(uio, ioflag) :
		    rmtfs_rw(uio);
	n = snprintf(b, sizeof(b), "%s\n", mp.crashed ? "crashed" :
	    mp.seen & S_READY ? wcn_stuck() ? "running, Wi-Fi stuck" :
	    "running" : mp.started ? "starting" :
	    "stopped");

	if (uio->uio_offset >= n)
		return 0;
	return uiomove(b + uio->uio_offset, n - uio->uio_offset, uio);
}

static int
mpssioctl(dev_t dev, u_long cmd, void *data, int flag, struct proc *p)
{
	int error = 0;

	if (minor(dev) != 0)
		return ENOTTY;
	switch (cmd) {
	case MPSSIOCSTOP:
		rw_enter_write(&mpss_lock);
		if (mp.started)
			error = mpss_stop();
		rw_exit_write(&mpss_lock);
		return error;
	case MPSSIOCCRASH:
		return wcn_crash();
	}
	return ENOTTY;
}

static int
mpsspoll(dev_t dev, int events, struct proc *p)
{
	if (minor(dev) == 1)
		return qrtr_poll(events);
	return events & (POLLIN | POLLRDNORM | POLLOUT | POLLWRNORM);
}

static const struct cdevsw mpss_cdevsw = {
	"mpss", mpssopen, mpssclose, mpssread, mpsswrite, mpssioctl, mpsspoll,
	NULL, NULL
};

void
qcmpss_mknodes(void)
{
	void make_node(const char *, enum vtype, mode_t, dev_t);

	if (mp.node == 0)
		return;
	cdev_register(CDEV_MPSS, &mpss_cdevsw);
	make_node("/dev/mpss", VCHR, 0600, makedev(CDEV_MPSS, 0));
	make_node("/dev/qrtr", VCHR, 0600, makedev(CDEV_MPSS, 1));
	make_node("/dev/rmtfs", VCHR, 0600, makedev(CDEV_MPSS, 2));
	make_node("/dev/wcn", VCHR, 0600, makedev(CDEV_MPSS, 3));
}

/* only note where we are; mpss_setup() does the rest at the first open */
static int
qcmpss_attach(struct device *self, struct fdt_attach_args *fa)
{
	if (cmdline_get("nompss"))
		return -1;
	mp.node = fa->fa_node;
	return 0;
}

static const char *const qcmpss_compat[] = {
	"qcom,qcm2290-mpss-pas", "qcom,sm6115-mpss-pas", NULL
};
static const struct cfdriver qcmpss_cd = {
	"qcmpss", qcmpss_compat, sizeof(struct device), qcmpss_attach, 0, 2,
	CD_DEFER | CD_QUIET
};
DRIVER(qcmpss_cd);
