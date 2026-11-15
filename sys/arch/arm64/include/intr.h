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
void	intr_dispatch(struct trapframe *);
int	fdt_intr_decode(int node, int idx, int *type);	/* -> GIC INTID */

#define IPI_NOP		0
#define IPI_RESCHED	1
#define IPI_HALT	2
#endif
