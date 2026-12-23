/*	$OpenBSD: qcuart.c,v 1.2 2026/09/03 09:36:40 kettenis Exp $	*/
/*
 * Copyright (c) 2026 Mark Kettenis <kettenis@openbsd.org>
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

/*
 * Qualcomm GENI serial engine UART (QUPv3), ported from OpenBSD's
 * qcuart(4).  unoq changes:
 *  - The engine is set up here (clocks, pins, FIFO packing, baud) since
 *    these UARTs are not the boot console (MCU link: serial1 = UART2,
 *    Bluetooth: serial2 = UART3).  Register values from Linux
 *    qcom-geni-se.c / qcom_geni_serial.c, used as hardware reference.
 *  - Our tty layer: queued output in t_outq, raw input via tty_rint();
 *    a transmit command sends up to a FIFO's worth of bytes, refilled
 *    from a task when the command completes.
 *  - Devices: /dev/ttyQ<n>, n = the node's serialN alias.
 */
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/malloc.h>
#include <sys/device.h>
#include <sys/conf.h>
#include <sys/tty.h>
#include <sys/task.h>
#include <sys/vnode.h>
#include <sys/fcntl.h>
#include <machine/cpufunc.h>
#include <machine/pmap.h>
#include <machine/intr.h>
#include <dev/ofw/fdt.h>
#include <dev/ofw/openfirm.h>
#include <dev/qcom/qcom.h>

#define GENI_FORCE_DEFAULT_REG		0x020
#define GENI_OUTPUT_CTRL		0x024
#define GENI_CGC_CTRL			0x028
#define GENI_STATUS			0x040
#define  GENI_STATUS_M_CMD_ACTIVE	(1U << 0)
#define GENI_SER_M_CLK_CFG		0x048
#define GENI_SER_S_CLK_CFG		0x04c
#define GENI_FW_REVISION_RO		0x068
#define GENI_BYTE_GRAN			0x254
#define GENI_DMA_MODE_EN		0x258
#define UART_TX_TRANS_CFG		0x25c
#define  UART_CTS_MASK			(1U << 1)
#define GENI_TX_PACKING_CFG0		0x260
#define GENI_TX_PACKING_CFG1		0x264
#define UART_TX_WORD_LEN		0x268
#define UART_TX_STOP_BIT_LEN		0x26c
#define GENI_UART_TX_TRANS_LEN		0x270
#define UART_RX_TRANS_CFG		0x280
#define GENI_RX_PACKING_CFG0		0x284
#define GENI_RX_PACKING_CFG1		0x288
#define UART_RX_WORD_LEN		0x28c
#define UART_LOOPBACK_CFG	0x22c
#define UART_RX_STALE_CNT		0x294
#define UART_TX_PARITY_CFG		0x2a4
#define UART_RX_PARITY_CFG		0x2a8
#define UART_MANUAL_RFR			0x2ac
#define GENI_M_CMD0			0x600
#define  GENI_M_CMD0_OPCODE_UART_START_TX (1U << 27)
#define GENI_M_CMD_CTRL			0x604
#define GENI_M_IRQ_STATUS		0x610
#define GENI_M_IRQ_EN			0x614
#define GENI_M_IRQ_CLEAR		0x618
#define  GENI_M_IRQ_CMD_DONE		(1U << 0)
#define  GENI_M_IRQ_SEC_IRQ		(1U << 31)
#define GENI_S_CMD0			0x630
#define  GENI_S_CMD0_OPCODE_UART_START_RX (1U << 27)
#define GENI_S_IRQ_STATUS		0x640
#define GENI_S_IRQ_EN			0x644
#define GENI_S_IRQ_CLEAR		0x648
#define  GENI_S_IRQ_RX_FIFO_WATERMARK	(1U << 26)
#define  GENI_S_IRQ_RX_FIFO_LAST	(1U << 27)
#define GENI_TX_FIFO			0x700
#define GENI_RX_FIFO			0x780
#define GENI_TX_FIFO_STATUS		0x800
#define GENI_RX_FIFO_STATUS		0x804
#define  GENI_RX_FIFO_STATUS_WC_MASK	0x1ffffff
#define GENI_TX_WATERMARK		0x80c
#define GENI_RX_WATERMARK		0x810
#define GENI_RX_RFR_WATERMARK		0x814
#define SE_DMA_TX_IRQ_CLR		0xc44
#define SE_DMA_RX_IRQ_CLR		0xd44
#define SE_GSI_EVENT_EN			0xe18
#define SE_IRQ_EN			0xe1c
#define SE_DMA_GENERAL_CFG		0xe30

#define GENI_PROTO_UART		2
#define FIFO_WORDS		16	/* default depth; 1 byte per word */
#define QUP_HW_VER		0x4	/* in the wrapper */

#define QCUART_MAX		6

struct qcuart_softc {
	struct device	 sc_dev;
	vaddr_t		 sc_base;
	int		 sc_se;		/* wrapper SE index, for the clock */
	int		 sc_unit;	/* serialN alias */
	int		 sc_oversample;
	struct tty	 sc_tty;
	char		 sc_name[16];
	volatile int	 sc_txbusy;
	struct task	 sc_txtask;
	unsigned long	 sc_overruns;
};

static struct qcuart_softc *qcuart_units[QCUART_MAX];

static inline uint32_t
rd(struct qcuart_softc *sc, uint32_t r)
{
	return mmio_read32(sc->sc_base + r);
}

static inline void
wr(struct qcuart_softc *sc, uint32_t r, uint32_t v)
{
	mmio_write32(sc->sc_base + r, v);
}

/* index N of the "<stem>N" alias that names node, or -1 */
static int
alias_index(int node, const char *stem)
{
	int aliases = OF_finddevice("/aliases");
	char prop[16], path[128];

	if (aliases == -1)
		return -1;
	for (int i = 0; i < 16; i++) {
		snprintf(prop, sizeof(prop), "%s%d", stem, i);
		if (OF_getprop(aliases, prop, path, sizeof(path)) <= 0)
			continue;
		path[sizeof(path) - 1] = 0;
		if (OF_finddevice(path) == node)
			return i;
	}
	return -1;
}

/* ---- baud ---- */

static int
qcuart_setspeed(struct qcuart_softc *sc, int baud)
{
	uint32_t want = (uint32_t)baud * sc->sc_oversample, clk, div;

	if (baud <= 0)
		return EINVAL;
	clk = qcgcc_qup_enable(sc->sc_se, want);
	if (clk == 0)
		return EIO;
	div = (clk + want - 1) / want;
	if (div == 0 || div > 0xfff)
		return EINVAL;
	wr(sc, GENI_SER_M_CLK_CFG, (div << 4) | 1);
	wr(sc, GENI_SER_S_CLK_CFG, (div << 4) | 1);
	return 0;
}

static int
qcuart_param(struct tty *tp, struct termios *t)
{
	struct qcuart_softc *sc = tp->t_sc;

	if (t->c_ispeed && t->c_ispeed != t->c_ospeed)
		return EINVAL;
	if ((t->c_cflag & CSIZE) != CS8)
		return EINVAL;			/* as in qcuart(4) */
	/* hardware flow control: let CTS gate the transmitter */
	wr(sc, UART_TX_TRANS_CFG, (t->c_cflag & CRTSCTS) ? 0 : UART_CTS_MASK);
	if (t->c_ospeed != tp->t_termios.c_ospeed || !(tp->t_state & TS_ISOPEN))
		return qcuart_setspeed(sc, t->c_ospeed);
	return 0;
}

/* ---- transmit ---- */

/* Start a transmit command with what t_outq holds; t_lock held. */
static void
qcuart_txfill(struct qcuart_softc *sc)
{
	struct tty *tp = &sc->sc_tty;
	int n, c;

	KASSERT(srw_held_excl(&tp->t_lock));
	if (__atomic_load_n(&sc->sc_txbusy, __ATOMIC_ACQUIRE) ||
	    (tp->t_state & TS_STOPPED))
		return;
	n = ttyq_len(&tp->t_outq);
	if (n == 0)
		return;
	if (n > FIFO_WORDS)
		n = FIFO_WORDS;
	sc->sc_txbusy = 1;
	wr(sc, GENI_M_IRQ_EN, rd(sc, GENI_M_IRQ_EN) | GENI_M_IRQ_CMD_DONE);
	wr(sc, GENI_UART_TX_TRANS_LEN, n);
	wr(sc, GENI_M_CMD0, GENI_M_CMD0_OPCODE_UART_START_TX);
	for (int i = 0; i < n && (c = ttyq_get(&tp->t_outq)) >= 0; i++)
		wr(sc, GENI_TX_FIFO, (uint8_t)c);
	ttywakeup(tp, &tp->t_outq);		/* room for writers */
}

static void
qcuart_txtask(void *arg)
{
	struct qcuart_softc *sc = arg;

	srw_enter(&sc->sc_tty.t_lock);
	qcuart_txfill(sc);
	srw_exit(&sc->sc_tty.t_lock);
}

static void
qcuart_start(struct tty *tp)
{
	qcuart_txfill(tp->t_sc);
}

static void
qcuart_oproc(struct tty *tp, int c)
{
	ttyq_put(&tp->t_outq, c);
}

/* ---- interrupt ---- */

static void
qcuart_rx_intr(struct qcuart_softc *sc)
{
	for (;;) {
		uint32_t stat = rd(sc, GENI_RX_FIFO_STATUS);

		if ((stat & GENI_RX_FIFO_STATUS_WC_MASK) == 0)
			break;
		if (tty_rint(&sc->sc_tty, (uint8_t)rd(sc, GENI_RX_FIFO)) < 0)
			sc->sc_overruns++;
	}
}

static int
qcuart_intr(void *arg, struct trapframe *tf)
{
	struct qcuart_softc *sc = arg;
	uint32_t m_stat, s_stat;

	(void)tf;
	m_stat = rd(sc, GENI_M_IRQ_STATUS);
	s_stat = rd(sc, GENI_S_IRQ_STATUS);
	wr(sc, GENI_M_IRQ_CLEAR, m_stat);
	wr(sc, GENI_S_IRQ_CLEAR, s_stat);
	m_stat &= rd(sc, GENI_M_IRQ_EN);
	if (m_stat & GENI_M_IRQ_CMD_DONE) {
		__atomic_store_n(&sc->sc_txbusy, 0, __ATOMIC_RELEASE);
		task_add(systq, &sc->sc_txtask);
	}
	if ((m_stat & GENI_M_IRQ_SEC_IRQ) ||
	    (s_stat & (GENI_S_IRQ_RX_FIFO_WATERMARK | GENI_S_IRQ_RX_FIFO_LAST)))
		qcuart_rx_intr(sc);
	return (m_stat | s_stat) ? 1 : 0;
}

/* ---- device ---- */

static struct qcuart_softc *
qcuart_sc(dev_t dev)
{
	int u = minor(dev);

	return (u >= 0 && u < QCUART_MAX) ? qcuart_units[u] : NULL;
}

static int
qcuart_open(dev_t dev, int flags, struct proc *p)
{
	struct qcuart_softc *sc = qcuart_sc(dev);
	struct tty *tp;
	int err;

	if (sc == NULL)
		return ENXIO;
	tp = &sc->sc_tty;
	srw_enter(&tp->t_lock);		/* first-open setup vs a second opener */
	if (!(tp->t_state & TS_ISOPEN)) {
		/* raw by default: these talk to other chips, not people */
		tp->t_iflag = 0;
		tp->t_oflag = 0;
		tp->t_lflag = 0;
		tp->t_cflag = CS8 | CREAD | CLOCAL;
		tp->t_cc[VMIN] = 1;
		tp->t_cc[VTIME] = 0;
		if ((err = qcuart_param(tp, &tp->t_termios)) != 0) {
			srw_exit(&tp->t_lock);
			return err;
		}
		ttyflush(tp, FREAD | FWRITE);
		/* receive engine on */
		wr(sc, GENI_S_IRQ_EN, rd(sc, GENI_S_IRQ_EN) |
		    GENI_S_IRQ_RX_FIFO_WATERMARK | GENI_S_IRQ_RX_FIFO_LAST);
		wr(sc, GENI_M_IRQ_EN, rd(sc, GENI_M_IRQ_EN) |
		    GENI_M_IRQ_SEC_IRQ);
		wr(sc, GENI_S_CMD0, GENI_S_CMD0_OPCODE_UART_START_RX);
	}
	err = ttyopen(tp, p, flags);
	srw_exit(&tp->t_lock);
	return err;
}

static int
qcuart_close(dev_t dev, int flags, struct proc *p)
{
	struct qcuart_softc *sc = qcuart_sc(dev);

	if (sc == NULL)
		return ENXIO;
	return ttyclose(&sc->sc_tty, p);
}

static int
qcuart_read(dev_t dev, struct uio *uio, int ioflag)
{
	struct qcuart_softc *sc = qcuart_sc(dev);

	if (sc == NULL)
		return ENXIO;
	return ttread(&sc->sc_tty, uio, ioflag);
}

static int
qcuart_write(dev_t dev, struct uio *uio, int ioflag)
{
	struct qcuart_softc *sc = qcuart_sc(dev);
	int err;

	if (sc == NULL)
		return ENXIO;
	err = ttwrite(&sc->sc_tty, uio, ioflag);	/* starts tx via t_start */
	return err;
}

static int
qcuart_ioctl(dev_t dev, u_long cmd, void *data, int fflag, struct proc *p)
{
	struct qcuart_softc *sc = qcuart_sc(dev);

	if (sc == NULL)
		return ENXIO;
	return ttioctl(&sc->sc_tty, cmd, data, fflag, p);
}

static int
qcuart_poll(dev_t dev, int events, struct proc *p)
{
	struct qcuart_softc *sc = qcuart_sc(dev);

	if (sc == NULL)
		return ENXIO;
	return ttpoll(&sc->sc_tty, events, p);
}

static struct tty *
qcuart_tty(dev_t dev)
{
	struct qcuart_softc *sc = qcuart_sc(dev);

	return sc ? &sc->sc_tty : NULL;
}

static const struct cdevsw qcuart_cdevsw = {
	"qcuart", qcuart_open, qcuart_close, qcuart_read, qcuart_write,
	qcuart_ioctl, qcuart_poll, qcuart_tty, NULL
};

/* Engine setup for FIFO mode, 8N1, one byte per FIFO word. */
static void
qcuart_hwinit(struct qcuart_softc *sc)
{
	/* geni_se_irq_clear */
	wr(sc, SE_GSI_EVENT_EN, 0);
	wr(sc, GENI_M_IRQ_CLEAR, 0xffffffff);
	wr(sc, GENI_S_IRQ_CLEAR, 0xffffffff);
	wr(sc, SE_DMA_TX_IRQ_CLR, 0xffffffff);
	wr(sc, SE_DMA_RX_IRQ_CLR, 0xffffffff);
	wr(sc, SE_IRQ_EN, 0xffffffff);
	/* geni_se_io_init */
	wr(sc, GENI_CGC_CTRL, rd(sc, GENI_CGC_CTRL) | 0x7f);
	wr(sc, SE_DMA_GENERAL_CFG, rd(sc, SE_DMA_GENERAL_CFG) | 0xf);
	wr(sc, GENI_OUTPUT_CTRL, 0x7f);
	wr(sc, GENI_FORCE_DEFAULT_REG, 1);
	/* FIFO mode, no DMA */
	wr(sc, GENI_DMA_MODE_EN, rd(sc, GENI_DMA_MODE_EN) & ~1U);
	/* packing: 8 bits per word, LSB first, one byte per word */
	wr(sc, GENI_TX_PACKING_CFG0, 0xf);
	wr(sc, GENI_TX_PACKING_CFG1, 0);
	wr(sc, GENI_RX_PACKING_CFG0, 0xf);
	wr(sc, GENI_RX_PACKING_CFG1, 0);
	wr(sc, GENI_BYTE_GRAN, 0);
	wr(sc, GENI_RX_WATERMARK, 2);
	wr(sc, GENI_RX_RFR_WATERMARK, FIFO_WORDS - 2);
	wr(sc, GENI_TX_WATERMARK, 2);
	/* 8N1, no parity, automatic RFR, stale timeout of 16 characters */
	wr(sc, UART_TX_WORD_LEN, 8);
	wr(sc, UART_RX_WORD_LEN, 8);
	wr(sc, UART_TX_STOP_BIT_LEN, 0);
	wr(sc, UART_TX_PARITY_CFG, 0);
	wr(sc, UART_RX_PARITY_CFG, 0);
	wr(sc, UART_RX_TRANS_CFG, 0);
	wr(sc, UART_TX_TRANS_CFG, UART_CTS_MASK);
	wr(sc, UART_MANUAL_RFR, 0);
	wr(sc, UART_RX_STALE_CNT, 10 * 16);
	/* interrupts on only once opened */
	wr(sc, GENI_M_IRQ_EN, 0);
	wr(sc, GENI_S_IRQ_EN, 0);
	/* boot option qcuart=loop: TX->RX and RFR->CTS inside the engine */
	if (strcmp(cmdline_get("qcuart"), "loop") == 0)
		wr(sc, UART_LOOPBACK_CFG, 3);
}

static int
qcuart_attach(struct device *self, struct fdt_attach_args *fa)
{
	struct qcuart_softc *sc = (struct qcuart_softc *)self;
	int node = fa->fa_node, parent = OF_parent(node), irq, type, unit;
	struct fdt_reg reg, preg;
	uint32_t proto, ver = 0;

	/* opt-in until proven on the board: a bad register access here
	 * stalls the bus and only a power cycle recovers */
	if (!cmdline_get("qcuart"))
		return -1;
	if (fdt_get_reg(fdt_node(node), 0, &reg))
		return -1;
	unit = alias_index(node, "serial");
	if (unit < 0 || unit >= QCUART_MAX || qcuart_units[unit]) {
		printf("qcuart: %#llx has no free serial alias\n",
		    (unsigned long long)reg.addr);
		return -1;
	}
	sc->sc_unit = unit;
	/* SE index within QUP wrapper 0: 0x4a80000 + 0x4000 * n */
	sc->sc_se = (int)((reg.addr - 0x4a80000) / 0x4000);
	printf("qcuart%d: SE%d pins\n", unit, sc->sc_se);
	qctlmm_apply_pinctrl(node, "default");
	printf("qcuart%d: clock\n", unit);
	if (qcgcc_qup_enable(sc->sc_se, 7372800) == 0) {
		printf("qcuart%d: no clock\n", unit);
		return -1;
	}
	sc->sc_base = pmap_mapdev(reg.addr, reg.size);
	printf("qcuart%d: registers\n", unit);
	proto = (rd(sc, GENI_FW_REVISION_RO) >> 8) & 0xff;
	if (proto != GENI_PROTO_UART) {
		printf("qcuart%d: engine runs protocol %u, not UART\n", unit,
		    proto);
		return -1;
	}
	if (parent > 0 && !fdt_get_reg(fdt_node(parent), 0, &preg)) {
		vaddr_t w = pmap_mapdev(preg.addr, preg.size);
		ver = mmio_read32(w + QUP_HW_VER);
	}
	/* IP versions 2.5 and later sample 16 times per bit, older 32 */
	sc->sc_oversample = ver >= 0x20050000 ? 16 : 32;
	qcuart_hwinit(sc);

	snprintf(sc->sc_name, sizeof(sc->sc_name), "ttyQ%d", unit);
	tty_init(&sc->sc_tty, sc->sc_name, qcuart_oproc);
	sc->sc_tty.t_sc = sc;
	sc->sc_tty.t_start = qcuart_start;
	sc->sc_tty.t_param = qcuart_param;
	sc->sc_tty.t_dev = makedev(CDEV_QCUART, unit);
	task_set(&sc->sc_txtask, qcuart_txtask, sc);

	irq = fdt_intr_decode(node, 0, &type);
	if (irq < 0 || intr_establish(irq, type, qcuart_intr, sc,
	    sc->sc_name) == NULL) {
		printf("qcuart%d: no interrupt\n", unit);
		return -1;
	}
	/* a chip on the line (Bluetooth): power it with its enable pin */
	for (int c = OF_child(node); c; c = OF_peer(c)) {
		static const char *const sup[] =
		    { "vddio", "vddxo", "vddrf", "vddch0" };
		uint32_t g[3];

		for (int i = 0; i < 4; i++)
			qcrpm_supply_enable(c, sup[i]);
		if (OF_getpropintarray(c, "enable-gpios", g, sizeof(g)) >= 8)
			qctlmm_gpio_out((int)g[1], !(g[2] & 1));
	}
	qcuart_units[unit] = sc;
	cdev_register(CDEV_QCUART, &qcuart_cdevsw);
	printf("qcuart%d at %#llx: GENI UART (SE%d, QUP %#x)%s\n", unit,
	    (unsigned long long)reg.addr, sc->sc_se, ver,
	    OF_child(node) ? ", has a child device" : "");
	return 0;
}

/* /dev/ttyQ<n>, once /dev exists */
void
qcuart_mknodes(void)
{
	void make_node(const char *, enum vtype, mode_t, dev_t);
	char path[24];

	for (int u = 0; u < QCUART_MAX; u++) {
		if (qcuart_units[u] == NULL)
			continue;
		snprintf(path, sizeof(path), "/dev/ttyQ%d", u);
		make_node(path, VCHR, 0660, makedev(CDEV_QCUART, u));
	}
}

static const char *const qcuart_compat[] = { "qcom,geni-uart", NULL };
static const struct cfdriver qcuart_cd = {
	"qcuart", qcuart_compat, sizeof(struct qcuart_softc), qcuart_attach,
	0, 6, CD_DEFER | CD_QUIET
};
DRIVER(qcuart_cd);
