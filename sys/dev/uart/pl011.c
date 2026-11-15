/* ARM PL011 UART (QEMU virt).  Polled console plus RX interrupt. */
#include <sys/systm.h>
#include <machine/cpufunc.h>
#include <machine/pmap.h>
#include <machine/intr.h>
#include <dev/ofw/fdt.h>
#include <dev/ofw/openfirm.h>
#include <dev/uart/uart.h>

#define UARTDR		0x00
#define UARTFR		0x18
#define  FR_RXFE	(1 << 4)
#define  FR_TXFF	(1 << 5)
#define UARTIMSC	0x38
#define  INT_RX		(1 << 4)
#define  INT_RT		(1 << 6)
#define UARTICR		0x44

static vaddr_t pl011_va;

static void
pl011_putc(void *arg, int c)
{
	int spin = 1000000;
	(void)arg;
	while ((mmio_read32(pl011_va + UARTFR) & FR_TXFF) && --spin)
		;
	mmio_write32(pl011_va + UARTDR, (uint32_t)c);
}

static int
pl011_getc(void *arg)
{
	(void)arg;
	if (mmio_read32(pl011_va + UARTFR) & FR_RXFE)
		return -1;
	return mmio_read32(pl011_va + UARTDR) & 0xff;
}

static int
pl011_intr(void *arg, struct trapframe *tf)
{
	int c;
	(void)tf;
	mmio_write32(pl011_va + UARTICR, INT_RX | INT_RT);
	while ((c = pl011_getc(arg)) >= 0)
		uart_rxchar(c);
	return 1;
}

static struct consdev pl011_cons = { "pl011", pl011_putc, pl011_getc, NULL };

int
pl011_cnattach(int node)
{
	struct fdt_reg reg;

	if (fdt_get_reg(fdt_node(node), 0, &reg))
		return -1;
	pl011_va = pmap_mapdev(reg.addr, reg.size);
	cn_register(&pl011_cons);
	return 0;
}

void
pl011_intr_attach(int node)
{
	int type, irq = fdt_intr_decode(node, 0, &type);

	if (irq < 0)
		return;
	intr_establish(irq, type, pl011_intr, NULL, "pl011");
	mmio_write32(pl011_va + UARTIMSC, INT_RX | INT_RT);
}
