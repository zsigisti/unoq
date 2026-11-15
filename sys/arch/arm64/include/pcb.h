#ifndef _MACHINE_PCB_H_
#define _MACHINE_PCB_H_
#include <sys/types.h>

struct fpreg {
	__uint128_t	fp_reg[32];
	uint32_t	fp_sr;
	uint32_t	fp_cr;
};

struct pcb {
	uint64_t	pcb_sp;		/* saved kernel SP at cpu_switchto */
	struct fpreg	pcb_fp;
};
#endif
