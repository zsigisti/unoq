/*
 * Qualcomm GENI serial engine in UART mode (QUP SE4 debug UART on the
 * UNO Q, JCTL header, 1.8 V).  Register sequence from OpenBSD qcuart(4).
 * U-Boot leaves the engine clocked and configured for 115200 8N1.
 *
 * Output is buffered: geni_putc() only queues the byte, and the clock
 * tick (qcgeni_tick, cpu0) hands the engine one transaction of up to a
 * FIFO's worth at a time.  Waiting for the wire instead cost ~87 us a
 * byte with interrupts off: every line
 * written to the console stalled the kernel (4.6 ms for a short echo).
 * Before the tick runs, and from panic() on (cons_polled), output is
 * synchronous again, the queue drained first so nothing is reordered.
 * A full queue drops bytes (counted); nobody listens on this UART
 * unless a debug adapter is plugged into JCTL.
 *
 * Boot option `geniloop` checks the path once at boot with the engine's
 * internal loopback (the console's input interrupt is not enabled then).
 */
#include <sys/systm.h>
#include <machine/cpufunc.h>
#include <machine/pmap.h>
#include <machine/intr.h>
#include <dev/ofw/fdt.h>
#include <dev/ofw/openfirm.h>
#include <dev/uart/uart.h>
#include <sys/lock.h>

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

#define GENI_HW_PARAM_0			0xe24
#define UART_LOOPBACK_CFG		0x22c

static vaddr_t	geni_va;
static int	geni_dead;	/* stop touching it after a timeout */

#define TXQ_SIZE	16384		/* power of two */
static char	 txq[TXQ_SIZE];
static unsigned	 txq_head, txq_tail;	/* head: next out; tail: next in */
static int	 tx_active;		/* a transaction is on the wire */
static int	 tx_ticking;		/* the tick drains the queue */
static unsigned	 tx_burst = 8;		/* bytes per transaction (FIFO words) */
static struct spinlock geni_lock;
unsigned	 geni_dropped;
int		 cons_polled;		/* panic: everything synchronous */

static int
wait_m(uint32_t bit)
{
	for (int spin = 2000000; spin; spin--)
		if (mmio_read32(geni_va + GENI_M_IRQ_STATUS) & bit)
			return 0;
	geni_dead = 1;
	return -1;
}

/* one byte, waiting for the wire; caller holds geni_lock */
static void
geni_putc_sync(int c)
{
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

/* the running transaction finished?  caller holds geni_lock */
static int
tx_done(void)
{
	uint32_t st;

	if (!tx_active)
		return 1;
	st = mmio_read32(geni_va + GENI_M_IRQ_STATUS);
	if (!(st & M_IRQ_CMD_DONE))
		return 0;
	mmio_write32(geni_va + GENI_M_IRQ_CLEAR,
	    M_IRQ_CMD_DONE | M_IRQ_TX_FIFO_WATERMARK);
	tx_active = 0;
	return 1;
}

/*
 * Start one transaction with the next bytes of the queue.  The FIFO is
 * empty when no transaction runs, and a burst is never more than its
 * depth, so all of it is written at once.  Caller holds geni_lock.
 */
static void
tx_start(void)
{
	unsigned n = (txq_tail - txq_head) & (TXQ_SIZE - 1);

	if (n == 0)
		return;
	if (n > tx_burst)
		n = tx_burst;
	mmio_write32(geni_va + GENI_M_IRQ_CLEAR,
	    M_IRQ_CMD_DONE | M_IRQ_TX_FIFO_WATERMARK);
	mmio_write32(geni_va + GENI_UART_TX_TRANS_LEN, n);
	mmio_write32(geni_va + GENI_M_CMD0, M_OPCODE_UART_START_TX);
	for (unsigned i = 0; i < n; i++) {
		mmio_write32(geni_va + GENI_TX_FIFO,
		    (uint8_t)txq[txq_head]);
		txq_head = (txq_head + 1) & (TXQ_SIZE - 1);
	}
	tx_active = 1;
}

/* empty the queue, waiting for the wire (panic, or before the tick) */
static void
tx_drain_sync(void)
{
	for (int spin = 20000000; spin && !tx_done(); spin--)
		;
	if (!tx_done()) {
		geni_dead = 1;
		return;
	}
	while (txq_head != txq_tail) {
		geni_putc_sync((uint8_t)txq[txq_head]);
		txq_head = (txq_head + 1) & (TXQ_SIZE - 1);
		if (geni_dead)
			return;
	}
}

static void
geni_putc(void *arg, int c)
{
	(void)arg;
	if (geni_dead)
		return;
	spin_lock(&geni_lock);
	if (!tx_ticking || cons_polled) {
		tx_drain_sync();
		if (!geni_dead)
			geni_putc_sync(c);
	} else {
		unsigned n = (txq_tail + 1) & (TXQ_SIZE - 1);
		if (n == txq_head)
			geni_dropped++;
		else {
			txq[txq_tail] = (char)c;
			txq_tail = n;
		}
	}
	spin_unlock(&geni_lock);
}

int
qcgeni_tick_busy(void)
{
	return geni_va != 0 && !geni_dead && tx_ticking && !cons_polled &&
	    (txq_head != txq_tail || tx_active);
}

/* clock tick, cpu0: keep the engine busy while there is output */
void
qcgeni_tick(void)
{
	if (geni_va == 0 || geni_dead || !tx_ticking || cons_polled)
		return;
	if (txq_head == txq_tail && !tx_active)
		return;
	if (!spin_trylock(&geni_lock))
		return;
	if (tx_done())
		tx_start();
	spin_unlock(&geni_lock);
}

/*
 * geniloop: send a line through the queue with the engine looped back
 * and read it from the receive FIFO.  Input interrupts are not on yet.
 */
static void
geni_selftest(void)
{
	static const char msg[] = "geni loopback 0123456789abcdefghijklmnop";
	char got[sizeof(msg)];
	unsigned n = 0;

	mmio_write32(geni_va + UART_LOOPBACK_CFG, 3);
	while (mmio_read32(geni_va + GENI_RX_FIFO_STATUS) & RX_WC_MASK)
		(void)mmio_read32(geni_va + GENI_RX_FIFO);
	for (const char *c = msg; *c; c++)
		geni_putc(NULL, *c);
	for (int spin = 50000000; spin && n < sizeof(msg) - 1; spin--) {
		qcgeni_tick();
		if (mmio_read32(geni_va + GENI_RX_FIFO_STATUS) & RX_WC_MASK)
			got[n++] = mmio_read32(geni_va + GENI_RX_FIFO) & 0xff;
	}
	got[n] = 0;
	spin_lock(&geni_lock);
	for (int spin = 20000000; spin && !tx_done(); spin--)
		;
	spin_unlock(&geni_lock);
	mmio_write32(geni_va + UART_LOOPBACK_CFG, 0);
	mmio_write32(geni_va + GENI_S_CMD0, S_OPCODE_UART_START_RX);
	printf("qcgeni: loopback %s (%u of %zu bytes, burst %u)\n",
	    strcmp(got, msg) == 0 ? "ok" : "FAILED", n, sizeof(msg) - 1,
	    tx_burst);
	if (strcmp(got, msg) != 0)
		printf("qcgeni: got \"%s\"\n", got);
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
	uint32_t depth;

	if (geni_dead)
		return;
	/* TX FIFO depth in words (one byte each); keep a margin */
	depth = (mmio_read32(geni_va + GENI_HW_PARAM_0) >> 16) & 0x3f;
	if (depth >= 4)
		tx_burst = depth > 32 ? 32 : depth;
	spin_lock(&geni_lock);
	tx_drain_sync();
	tx_ticking = 1;
	spin_unlock(&geni_lock);
	if (cmdline_get("geniloop"))
		geni_selftest();
	if (irq < 0)
		return;
	intr_establish(irq, type, geni_intr, NULL, "qcgeni");
	mmio_write32(geni_va + GENI_S_IRQ_EN,
	    S_IRQ_RX_FIFO_WATERMARK | S_IRQ_RX_FIFO_LAST);
}
