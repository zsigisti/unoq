/*
 * Qualcomm GENI serial engine in UART mode (QUP SE4 debug UART on the
 * UNO Q, JCTL header, 1.8 V).  Register sequence from OpenBSD qcuart(4).
 * U-Boot leaves the engine clocked and configured for 115200 8N1.
 */
#include <sys/systm.h>
#include <machine/cpufunc.h>
#include <machine/pmap.h>
#include <machine/intr.h>
#include <dev/ofw/fdt.h>
#include <dev/ofw/openfirm.h>
#include <dev/uart/uart.h>

#define GENI_UART_TX_TRANS_LEN		0x270
#define GENI_M_CMD0			0x600
#define  M_OPCODE_UART_START_TX		(1U << 27)
#define GENI_M_IRQ_STATUS		0x610
#define GENI_M_IRQ_EN			0x614
#define GENI_M_IRQ_CLEAR		0x618
#define  M_IRQ_CMD_DONE			(1U << 0)
#define  M_IRQ_TX_FIFO_WATERMARK	(1U << 30)
#define GENI_S_CMD0			0x630
#define  S_OPCODE_UART_START_RX		(1U << 27)
#define GENI_S_IRQ_STATUS		0x640
#define GENI_S_IRQ_EN			0x644
#define GENI_S_IRQ_CLEAR		0x648
#define  S_IRQ_RX_FIFO_WATERMARK	(1U << 26)
#define  S_IRQ_RX_FIFO_LAST		(1U << 27)
#define GENI_TX_FIFO			0x700
#define GENI_RX_FIFO			0x780
#define GENI_RX_FIFO_STATUS		0x804
#define  RX_WC_MASK			0x1ffffff
#define GENI_TX_FIFO_WATERMARK		0x80c

static vaddr_t	geni_va;
static int	geni_dead;	/* stop touching it after a timeout */

static int
wait_m(uint32_t bit)
{
	for (int spin = 2000000; spin; spin--)
		if (mmio_read32(geni_va + GENI_M_IRQ_STATUS) & bit)
			return 0;
	geni_dead = 1;
	return -1;
}

static void
geni_putc(void *arg, int c)
{
	(void)arg;
	if (geni_dead)
		return;
	mmio_write32(geni_va + GENI_TX_FIFO_WATERMARK, 2);
	mmio_write32(geni_va + GENI_UART_TX_TRANS_LEN, 1);
	mmio_write32(geni_va + GENI_M_CMD0, M_OPCODE_UART_START_TX);
	if (wait_m(M_IRQ_TX_FIFO_WATERMARK))
		return;
	mmio_write32(geni_va + GENI_TX_FIFO, (uint32_t)c);
	mmio_write32(geni_va + GENI_M_IRQ_CLEAR, M_IRQ_TX_FIFO_WATERMARK);
	if (wait_m(M_IRQ_CMD_DONE))
		return;
	mmio_write32(geni_va + GENI_M_IRQ_CLEAR, M_IRQ_CMD_DONE);
}

static int
geni_getc(void *arg)
{
	(void)arg;
	if (geni_dead)
		return -1;
	if ((mmio_read32(geni_va + GENI_RX_FIFO_STATUS) & RX_WC_MASK) == 0)
		return -1;
	return mmio_read32(geni_va + GENI_RX_FIFO) & 0xff;
}

static int
geni_intr(void *arg, struct trapframe *tf)
{
	uint32_t st = mmio_read32(geni_va + GENI_S_IRQ_STATUS);
	int c;
	(void)tf;

	mmio_write32(geni_va + GENI_S_IRQ_CLEAR, st);
	while ((c = geni_getc(arg)) >= 0)
		uart_rxchar(c);
	/* re-arm the receive command */
	mmio_write32(geni_va + GENI_S_CMD0, S_OPCODE_UART_START_RX);
	return 1;
}

static struct consdev geni_cons = { "qcgeni", geni_putc, geni_getc, NULL };

int
qcgeni_cnattach(int node)
{
	struct fdt_reg reg;

	if (fdt_get_reg(fdt_node(node), 0, &reg))
		return -1;
	geni_va = pmap_mapdev(reg.addr, reg.size);
	mmio_write32(geni_va + GENI_M_IRQ_EN, 0);
	mmio_write32(geni_va + GENI_S_IRQ_EN, 0);
	mmio_write32(geni_va + GENI_S_CMD0, S_OPCODE_UART_START_RX);
	cn_register(&geni_cons);
	return 0;
}

void
qcgeni_intr_attach(int node)
{
	int type, irq = fdt_intr_decode(node, 0, &type);

	if (irq < 0 || geni_dead)
		return;
	intr_establish(irq, type, geni_intr, NULL, "qcgeni");
	mmio_write32(geni_va + GENI_S_IRQ_EN,
	    S_IRQ_RX_FIFO_WATERMARK | S_IRQ_RX_FIFO_LAST);
}
