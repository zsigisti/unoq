#ifndef _MACHINE_FRAME_H_
#define _MACHINE_FRAME_H_

/* Layout shared with vectors.S. */
#define TF_X		0
#define TF_LR		(30 * 8)
#define TF_SP		(31 * 8)
#define TF_ELR		(32 * 8)
#define TF_SPSR		(33 * 8)
#define TF_ESR		(34 * 8)
#define TF_FAR		(35 * 8)
#define TF_SIZE		(36 * 8)
#define CI_CURPROC	16		/* struct cpu_info */

#ifndef __ASSEMBLER__
#include <sys/param.h>
struct trapframe {
	uint64_t	tf_x[30];
	uint64_t	tf_lr;
	uint64_t	tf_sp;		/* SP_EL0 for user frames */
	uint64_t	tf_elr;
	uint64_t	tf_spsr;
	uint64_t	tf_esr;
	uint64_t	tf_far;
};
_Static_assert(sizeof(struct trapframe) == TF_SIZE, "trapframe");

#define PSR_M_EL0t	0x0
#define PSR_M_EL1h	0x5
#define PSR_M_MASK	0xf
#define PSR_F		(1 << 6)
#define PSR_I		(1 << 7)
#define PSR_A		(1 << 8)
#define PSR_D		(1 << 9)
#define PSR_C		(1U << 29)
#define TRAPF_USERMODE(tf)	(((tf)->tf_spsr & PSR_M_MASK) == PSR_M_EL0t)
#endif
#endif
