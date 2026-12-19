/* Synchronous exceptions and interrupt entry. */
#include <sys/systm.h>
#include <machine/frame.h>
#include <machine/cpufunc.h>
#include <machine/intr.h>
#include <machine/cpu.h>
#include <sys/proc.h>
#include <uvm/uvm_extern.h>

#define ESR_EC(e)	(((e) >> 26) & 0x3f)
#define EC_SVC64	0x15
#define EC_IABT_EL0	0x20
#define EC_IABT_EL1	0x21
#define EC_PC_ALIGN	0x22
#define EC_DABT_EL0	0x24
#define EC_DABT_EL1	0x25
#define EC_SP_ALIGN	0x26
#define EC_FP		0x07
#define EC_BRK		0x3c
#define EC_SOFTSTP_EL0	0x32	/* software step from EL0 (ptrace PT_STEP) */

void	syscall(struct trapframe *);
int	uvm_fault_trap(struct trapframe *, int user);
void	userret(struct trapframe *);
void	trapsignal_fault(struct trapframe *, int sig, int code);

static const char *
ec_name(uint32_t ec)
{
	switch (ec) {
	case 0x00: return "unknown/undefined instruction";
	case EC_FP: return "FP/SIMD access";
	case EC_SVC64: return "svc";
	case 0x18: return "msr/mrs trap";
	case EC_IABT_EL0: case EC_IABT_EL1: return "instruction abort";
	case EC_PC_ALIGN: return "PC alignment";
	case EC_DABT_EL0: case EC_DABT_EL1: return "data abort";
	case EC_SP_ALIGN: return "SP alignment";
	case EC_BRK: return "brk";
	}
	return "?";
}

void
dump_frame(struct trapframe *tf)
{
	for (int i = 0; i < 30; i += 2)
		printf("x%-2d %016llx  x%-2d %016llx\n", i, tf->tf_x[i], i + 1,
		    tf->tf_x[i + 1]);
	printf("lr  %016llx  sp  %016llx\n", tf->tf_lr, tf->tf_sp);
	printf("elr %016llx  spsr %08llx\n", tf->tf_elr, tf->tf_spsr);
	printf("esr %08llx (%s)  far %016llx\n", tf->tf_esr,
	    ec_name(ESR_EC(tf->tf_esr)), tf->tf_far);
}

void
trap_bad(struct trapframe *tf, int kind)
{
	printf("\nunexpected exception vector %d on cpu%d\n", kind,
	    cpu_number());
	dump_frame(tf);
	panic("bad exception");
}

void
trap_el1_sync(struct trapframe *tf)
{
	uint32_t ec = ESR_EC(tf->tf_esr);

	if (!(tf->tf_spsr & PSR_I))
		intr_enable();
	if (ec == EC_DABT_EL1 || ec == EC_IABT_EL1) {
		int locked = 0, bad;

		/*
		 * copyin/copyout touching a user page.  uvm runs under the
		 * giant lock, and a syscall that runs without it (see
		 * syscall.c) gets here unlocked: take it for the fault.
		 * uvm_fault_trap never resolves a kernel address, so those
		 * take no lock (a fault in an interrupt handler on kernel
		 * memory does not spin here on its way to the panic).
		 */
		if (tf->tf_far < VM_MAXUSER_ADDRESS && !KERNEL_LOCKED()) {
			KERNEL_LOCK();
			locked = 1;
		}
		bad = uvm_fault_trap(tf, 0);
		if (locked)
			KERNEL_UNLOCK();
		if (bad == 0)
			return;
	}
	printf("\nkernel trap: %s on cpu%d\n", ec_name(ec), cpu_number());
	dump_frame(tf);
	panic("kernel fault");
}

void
trap_irq(struct trapframe *tf)
{
	intr_dispatch(tf);
}

void
trap_irq_user(struct trapframe *tf)
{
	intr_dispatch(tf);
	userret(tf);
}

void
trap_el0_sync(struct trapframe *tf)
{
	uint32_t ec = ESR_EC(tf->tf_esr);

	intr_enable();
	switch (ec) {
	case EC_SVC64:
		syscall(tf);
		break;
	case EC_DABT_EL0:
	case EC_IABT_EL0: {
		int bad;
		curproc->p_glsite = P_GLSITE_FAULT;
		KERNEL_LOCK();
		bad = uvm_fault_trap(tf, 1);
		KERNEL_UNLOCK();
		curproc->p_glsite = 0;
		if (bad)
			trapsignal_fault(tf, 11 /* SIGSEGV */, 0);
		break;
	}
	case EC_PC_ALIGN:
	case EC_SP_ALIGN:
		trapsignal_fault(tf, 10 /* SIGBUS */, 0);
		break;
	case EC_BRK:
		trapsignal_fault(tf, 5 /* SIGTRAP */, 0);
		break;
	case EC_SOFTSTP_EL0:
		tf->tf_spsr &= ~(1ULL << 21);	/* SS: one step at a time */
		trapsignal_fault(tf, 5 /* SIGTRAP */, 2 /* TRAP_TRACE */);
		break;
	default:
		trapsignal_fault(tf, 4 /* SIGILL */, 0);
		break;
	}
	userret(tf);
}
