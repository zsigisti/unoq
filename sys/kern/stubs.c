/* Temporary stubs until the process layer lands. */
#include <sys/systm.h>
#include <machine/frame.h>
void syscall(struct trapframe *tf) { (void)tf; panic("syscall"); }
int uvm_fault_trap(struct trapframe *tf, int u) { (void)tf; (void)u; return -1; }
void userret(struct trapframe *tf) { (void)tf; }
void trapsignal_fault(struct trapframe *tf, int s, int c) { (void)tf; (void)s; (void)c; panic("user fault"); }
void hardclock(struct trapframe *tf) { (void)tf; }
void ipi_handler(int i, struct trapframe *tf) { (void)i; (void)tf; }
void uart_rxchar(int c) { (void)c; }
