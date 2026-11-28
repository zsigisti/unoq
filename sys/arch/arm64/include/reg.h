/* arm64 registers as ptrace(2) moves them: OpenBSD's layout. */
#ifndef _MACHINE_REG_H_
#define _MACHINE_REG_H_
#include <machine/pcb.h>	/* struct fpreg */

struct reg {
	uint64_t	r_reg[30];
	uint64_t	r_lr;
	uint64_t	r_sp;
	uint64_t	r_pc;
	uint64_t	r_spsr;
	uint64_t	r_tpidr;
};

#endif
