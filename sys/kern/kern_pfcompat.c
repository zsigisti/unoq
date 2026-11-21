/*
 * Kernel pieces pf(4) needs that the rest of unoq doesn't: pc_lock, from
 * OpenBSD kern_lock.c (the MULTIPROCESSOR variant: the network stack is
 * under one lock today, but the readers of a pc_lock don't take it).
 */
#include <sys/pclock.h>
#include <sys/atomic.h>

#ifndef CPU_BUSY_CYCLE
#define CPU_BUSY_CYCLE()	__asm volatile("yield" ::: "memory")
#endif

void
pc_lock_init(struct pc_lock *pcl)
{
	pcl->pcl_gen = 0;
}

unsigned int
pc_sprod_enter(struct pc_lock *pcl)
{
	unsigned int gen;

	gen = pcl->pcl_gen;
	pcl->pcl_gen = ++gen;
	membar_producer();
	return (gen);
}

void
pc_sprod_leave(struct pc_lock *pcl, unsigned int gen)
{
	membar_producer();
	pcl->pcl_gen = ++gen;
}

unsigned int
pc_mprod_enter(struct pc_lock *pcl)
{
	unsigned int gen, ngen, ogen;

	gen = pcl->pcl_gen;
	for (;;) {
		while (gen & 1) {
			CPU_BUSY_CYCLE();
			gen = pcl->pcl_gen;
		}
		ngen = 1 + gen;
		ogen = atomic_cas_uint(&pcl->pcl_gen, gen, ngen);
		if (gen == ogen)
			break;
		CPU_BUSY_CYCLE();
		gen = ogen;
	}
	membar_enter_after_atomic();
	return (ngen);
}

void
pc_mprod_leave(struct pc_lock *pcl, unsigned int gen)
{
	membar_exit();
	pcl->pcl_gen = ++gen;
}

void
pc_cons_enter(struct pc_lock *pcl, unsigned int *genp)
{
	unsigned int gen;

	gen = pcl->pcl_gen;
	while (gen & 1) {
		CPU_BUSY_CYCLE();
		gen = pcl->pcl_gen;
	}
	membar_consumer();
	*genp = gen;
}

int
pc_cons_leave(struct pc_lock *pcl, unsigned int *genp)
{
	unsigned int gen;

	membar_consumer();
	gen = pcl->pcl_gen;
	if (gen & 1) {
		do {
			CPU_BUSY_CYCLE();
			gen = pcl->pcl_gen;
		} while (gen & 1);
	} else if (gen == *genp)
		return (0);
	*genp = gen;
	return (EBUSY);
}

/* nanoseconds per hardclock tick; agtimer runs hz = 100 */
int	tick_nsec = 1000000000 / 100;

/* /dev/pf, a cloning node as in OpenBSD: each open gets its own unit
 * (pf keeps rule set transactions per unit) */
#include <sys/conf.h>
#include <sys/stat.h>

int	pfopen(dev_t, int, int, struct proc *);
int	pfclose(dev_t, int, int, struct proc *);
int	pfioctl(dev_t, u_long, caddr_t, int, struct proc *);

static int
pf_cdev_open(dev_t dev, int flag, struct proc *p)
{
	return (pfopen(dev, flag, S_IFCHR, p));
}

static int
pf_cdev_close(dev_t dev, int flag, struct proc *p)
{
	return (pfclose(dev, flag, S_IFCHR, p));
}

static int
pf_cdev_ioctl(dev_t dev, u_long cmd, void *addr, int flag, struct proc *p)
{
	return (pfioctl(dev, cmd, addr, flag, p));
}

static const struct cdevsw pf_cdevsw = {
	.d_name = "pf",
	.d_open = pf_cdev_open,
	.d_close = pf_cdev_close,
	.d_ioctl = pf_cdev_ioctl,
};

void
pf_cdev_attach(void)
{
	cdev_register(CDEV_PF, &pf_cdevsw);
	cdev_setclone(CDEV_PF);
}
