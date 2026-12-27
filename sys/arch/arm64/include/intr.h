#ifndef _MACHINE_INTR_H_
#define _MACHINE_INTR_H_
#include <sys/param.h>
struct trapframe;

typedef int (*intr_handler_t)(void *arg, struct trapframe *);

#define IST_LEVEL	0
#define IST_EDGE	1

void	gic_init(void);
void	gic_init_secondary(void);
void	*intr_establish(int irq, int type, intr_handler_t, void *arg,
	    const char *name);
void	intr_enable_irq(int irq);
void	intr_disable_irq(int irq);
void	intr_send_ipi(int cpu, int ipi);
int	intr_count(int, char *, size_t, uint64_t *, int *);
void	intr_dispatch(struct trapframe *);
struct cpu_info;
struct intrload;
int	intr_tick(struct cpu_info *);
int	intr_load(int, struct intrload *);
int	fdt_intr_decode(int node, int idx, int *type);	/* -> GIC INTID */

#define IPI_NOP		0
#define IPI_RESCHED	1
#define IPI_HALT	2
/*
 * Interrupt priority levels, for OpenBSD code.  unoq has no spl(9): a
 * mutex masks every interrupt on its CPU, so the levels are only names.
 */
#define IPL_NONE	0
#define IPL_SOFTCLOCK	1
#define IPL_SOFTNET	2
#define IPL_SOFTTTY	3
#define IPL_BIO		4
#define IPL_NET		5
#define IPL_TTY		6
#define IPL_VM		7
#define IPL_AUDIO	8
#define IPL_CLOCK	9
#define IPL_SCHED	10
#define IPL_HIGH	11
#define IPL_MPFLOOR	IPL_TTY
#define IPL_MPSAFE	0x100
#define splsoftnet()	0
#define splnet()	0
#define splhigh()	0	/* knote() only runs in thread context, klist-locked */
#define splx(s)		((void)(s))
#define splassert(l)	do { } while (0)
#define soft_splassert(l) do { } while (0)
#endif
