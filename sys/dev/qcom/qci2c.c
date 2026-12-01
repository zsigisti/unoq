/*
 * Qualcomm GENI serial engine as an I2C master: polled FIFO mode, 100 kHz,
 * one byte per FIFO word.  Register use follows Linux i2c-qcom-geni.c.
 *
 * For now it serves the ANX7625 (USB-C port controller and DP bridge in
 * front of the UNO Q's USB-C connector): at attach it reports the chip's
 * firmware and Type-C state, read-only.
 */
#include <sys/systm.h>
#include <machine/cpufunc.h>
#include <machine/pmap.h>
#include <dev/ofw/fdt.h>
#include <dev/ofw/openfirm.h>
#include <dev/qcom/qcom.h>

#define GENI_FORCE_DEFAULT_REG	0x020
#define GENI_OUTPUT_CTRL	0x024
#define GENI_CGC_CTRL		0x028
#define GENI_SER_M_CLK_CFG	0x048
#define GENI_FW_REVISION_RO	0x068
#define GENI_BYTE_GRAN		0x254
#define GENI_DMA_MODE_EN	0x258
#define GENI_TX_PACKING_CFG0	0x260
#define GENI_TX_PACKING_CFG1	0x264
#define SE_I2C_TX_TRANS_LEN	0x26c
#define SE_I2C_RX_TRANS_LEN	0x270
#define SE_I2C_SCL_COUNTERS	0x278
#define GENI_RX_PACKING_CFG0	0x284
#define GENI_RX_PACKING_CFG1	0x288
#define GENI_M_CMD0		0x600
#define GENI_M_CMD_CTRL		0x604
#define  M_CMD_ABORT		(1U << 1)
#define GENI_M_IRQ_STATUS	0x610
#define GENI_M_IRQ_EN		0x614
#define GENI_M_IRQ_CLEAR	0x618
#define  M_CMD_DONE		(1U << 0)
#define  M_ERRORS		(0xeU | (0x3fU << 9))	/* overrun, illegal,
							   failure, GP 0-5 */
#define  M_GP_IRQ_1		(1U << 10)		/* address NACK */
#define GENI_S_IRQ_CLEAR	0x648
#define GENI_TX_FIFO		0x700
#define GENI_RX_FIFO		0x780
#define GENI_RX_FIFO_STATUS	0x804
#define  RX_FIFO_WC		0x1ffffffU
#define SE_DMA_TX_IRQ_CLR	0xc44
#define SE_DMA_RX_IRQ_CLR	0xd44
#define SE_GSI_EVENT_EN		0xe18
#define SE_IRQ_EN		0xe1c
#define SE_DMA_GENERAL_CFG	0xe30

#define GENI_PROTO_I2C		3
#define I2C_WRITE		1
#define I2C_READ		2
#define STOP_STRETCH		(1U << 2)	/* no STOP: a read follows */
#define SLV_ADDR_SHFT		9

static vaddr_t	i2c_base;
static uint32_t	last_status;

static inline uint32_t rd(uint32_t r) { return mmio_read32(i2c_base + r); }
static inline void wr(uint32_t r, uint32_t v) { mmio_write32(i2c_base + r, v); }

/* wait for the command to finish; 0, ENXIO (no ACK) or EIO */
static int
i2c_wait(void)
{
	uint32_t st = 0;

	for (int i = 0; i < 20000; i++) {	/* 200 ms */
		st = rd(GENI_M_IRQ_STATUS);
		if (st & (M_CMD_DONE | M_ERRORS))
			break;
		delay(10);
	}
	wr(GENI_M_IRQ_CLEAR, st);
	last_status = st;
	if (st & M_GP_IRQ_1)
		return ENXIO;
	if ((st & M_ERRORS) || !(st & M_CMD_DONE)) {
		if (!(st & M_CMD_DONE)) {
			wr(GENI_M_CMD_CTRL, M_CMD_ABORT);
			delay(1000);
			wr(GENI_M_IRQ_CLEAR, 0xffffffff);
		}
		return EIO;
	}
	return 0;
}

/* write n bytes to 7-bit address a; stop=0 leaves the bus for a read */
static int
i2c_write(int a, const uint8_t *p, int n, int stop)
{
	wr(GENI_M_IRQ_CLEAR, 0xffffffff);
	wr(SE_I2C_TX_TRANS_LEN, n);
	wr(GENI_M_CMD0, (I2C_WRITE << 27) | ((uint32_t)a << SLV_ADDR_SHFT) |
	    (stop ? 0 : STOP_STRETCH));
	for (int i = 0; i < n; i++)
		wr(GENI_TX_FIFO, p[i]);
	return i2c_wait();
}

static int
i2c_read(int a, uint8_t *p, int n)
{
	int got = 0, err;

	wr(GENI_M_IRQ_CLEAR, 0xffffffff);
	while (rd(GENI_RX_FIFO_STATUS) & RX_FIFO_WC)	/* stale bytes */
		(void)rd(GENI_RX_FIFO);
	wr(SE_I2C_RX_TRANS_LEN, n);
	wr(GENI_M_CMD0, (I2C_READ << 27) | ((uint32_t)a << SLV_ADDR_SHFT));
	for (int i = 0; i < 20000 && got < n; i++) {
		uint32_t wc = rd(GENI_RX_FIFO_STATUS) & RX_FIFO_WC;
		while (wc-- && got < n)
			p[got++] = (uint8_t)rd(GENI_RX_FIFO);
		if (got < n)
			delay(10);
	}
	err = i2c_wait();
	return err ? err : got == n ? 0 : EIO;
}

/* one register of an 8-bit-register device; -1 on error */
int
qci2c_readreg(int addr, uint8_t reg)
{
	uint8_t v;

	if (i2c_base == 0 || i2c_write(addr, &reg, 1, 0) || i2c_read(addr, &v, 1))
		return -1;
	return v;
}

int
qci2c_writereg(int addr, uint8_t reg, uint8_t val)
{
	uint8_t b[2] = { reg, val };

	if (i2c_base == 0)
		return EIO;
	return i2c_write(addr, b, 2, 1);
}

/* raw: status of the address+register write and of the read */
static void
i2c_probe_raw(void)
{
	static const uint8_t addrs[] = { 0x2a, 0x2c, 0x38, 0x39, 0x3d, 0x3f,
	    0x42, 0x58 };
	static const uint8_t regs[] = { 0x00, 0x01, 0x05, 0x45 };

	for (unsigned i = 0; i < nitems(addrs); i++) {
		char line[200];
		int n = snprintf(line, sizeof(line), "qci2c: raw %02x:",
		    addrs[i]);
		for (unsigned j = 0; j < nitems(regs); j++) {
			uint8_t r = regs[j], v = 0xee;
			int we = i2c_write(addrs[i], &r, 1, 0);
			uint32_t ws = last_status;
			int re = we ? -1 : i2c_read(addrs[i], &v, 1);
			n += snprintf(line + n, sizeof(line) - n,
			    " r%02x[w%d/%x r%d/%x]=%02x", r, we, ws, re,
			    we ? 0 : last_status, v);
		}
		printf("%s\n", line);
	}
}

/* every 7-bit address that ACKs a register-0 read, twice (stability) */
static void
i2c_scan(void)
{
	char line[200];
	int n;

	for (int pass = 0; pass < 2; pass++) {
		n = snprintf(line, sizeof(line), "qci2c: scan %d:", pass);
		for (int a = 0x08; a < 0x78 && n < (int)sizeof(line) - 8; a++) {
			int v = qci2c_readreg(a, 0);
			if (v >= 0)
				n += snprintf(line + n, sizeof(line) - n,
				    " %02x=%02x", a, v);
		}
		printf("%s (last irq %#x)\n", line, last_status);
	}
}

/* ANX7625 (Linux anx7625.h): 8-bit addresses there, 7-bit here */
#define ANX_RX_P0	(0x7e >> 1)
#define ANX_TCPC	(0x58 >> 1)
#define FLASH_LOAD_STA	0x05
#define OCM_FW_VERSION	0x31
#define OCM_FW_REVERSION 0x32
#define INTERFACE_CHANGE_INT 0x44
#define SYSTEM_STSTUS	0x45
#define NEW_CC_STATUS	0x46
#define XTAL_FRQ_SEL	0x3f
#define  XTAL_FRQ_27M	(4 << 5)	/* Y3001 is 27 MHz */
#define  XTAL_FRQ_19M2	0		/* try the other xtal too */
#define R_BOOT_RETRY	0x00
#define R_RAM_ADDR_H	0x01
#define R_RAM_LEN_H	0x03
#define R_FLASH_RW_CTRL 0x33
#define  FLASH_READ	(1 << 1)
#define  RDID_READ_EN	(1 << 4)
#define ANX_TX_P0	(0x70 >> 1)
#define ANX_TX_P1	(0x7a >> 1)
#define ANX_RX_P1	(0x84 >> 1)

/*
 * The chip's own MCU (OCM) shares the I2C slaves with us: before using a
 * different slave address, write 0 to a reserved register of it (vendor
 * driver: i2c_access_workaround), or accesses collide with the OCM's.
 */
static int anx_last = -1;

static void
anx_select(int a)
{
	uint8_t rsvd;

	if (a == anx_last)
		return;
	anx_last = a;
	rsvd = a == ANX_TX_P0 ? 0xd1 : a == ANX_TX_P1 ? 0x60 :
	    a == ANX_RX_P0 ? 0x39 : a == ANX_RX_P1 ? 0x7f : 0x00;
	(void)qci2c_writereg(a, rsvd, 0);
}

static int
anx_rd(int a, uint8_t reg)
{
	anx_select(a);
	return qci2c_readreg(a, reg);
}

static int
anx_wr(int a, uint8_t reg, uint8_t v)
{
	anx_select(a);
	return qci2c_writereg(a, reg, v);
}

/*
 * Power-up sequence (Linux anx7625_power_on): POWER_EN (TLMM 45), then
 * RESET_N (TLMM 44), 10 ms apart; the on-chip MCU (OCM) then loads its
 * firmware from the chip's flash.  The board's own power does not pass
 * through the chip (VBUS goes to the PMIC; the ANX only senses it).
 */
#define ANX_GPIO_RESET_N	44
#define ANX_GPIO_POWER_EN	45

static int
anx7625_ocm_wait(int ms)
{
	int ld = -1;

	for (int i = 0; i < ms; i++) {
		ld = anx_rd(ANX_RX_P0, FLASH_LOAD_STA);
		if (ld >= 0 && (ld & 0x80))
			return ld;
		delay(1000);
	}
	return ld;
}

static void
anx7625_dump_boot_regs(const char *tag)
{
	printf("anx7625: %s r00(retry) %#x r01 %#x r03(lenH) %#x "
	    "sta05 %#x xtal %#x\n", tag,
	    anx_rd(ANX_RX_P0, R_BOOT_RETRY), anx_rd(ANX_RX_P0, R_RAM_ADDR_H),
	    anx_rd(ANX_RX_P0, R_RAM_LEN_H), anx_rd(ANX_RX_P0, FLASH_LOAD_STA),
	    anx_rd(ANX_RX_P0, XTAL_FRQ_SEL));
}

/* one power-on attempt at the given xtal setting; returns load status.
 * `slow` gives the rails a coreboot-like settle (PWREN, 100 ms, then
 * reset release) instead of the snappy vendor timing. */
static int
anx7625_power_try(uint8_t xtal, int wait_ms, int slow)
{
	int ld;

	qctlmm_gpio_out(ANX_GPIO_RESET_N, 0);
	delay(1100);
	qctlmm_gpio_out(ANX_GPIO_POWER_EN, 0);
	delay(slow ? 100000 : 50000);
	qctlmm_gpio_out(ANX_GPIO_POWER_EN, 1);
	delay(slow ? 100100 : 20100);
	qctlmm_gpio_out(ANX_GPIO_RESET_N, 1);
	delay(slow ? 50100 : 10100);
	anx_last = -1;
	(void)anx_wr(ANX_RX_P0, XTAL_FRQ_SEL, xtal);
	/* a boot-retry kick, as the vendor flow does for key loads */
	(void)anx_wr(ANX_RX_P0, R_BOOT_RETRY, 0x00);
	ld = anx7625_ocm_wait(wait_ms);
	printf("anx7625: power-on xtal %#x%s: load status %#x\n", xtal,
	    slow ? " slow" : "", ld);
	return ld;
}

/* vendor anx7625_power_on_init: up to 5 tries of power on, crystal
 * select, wait for the OCM to have loaded its firmware from flash.
 * Debug ("anxreset"): much longer waits, both xtal settings, a slow
 * no-reset wait first, and a register dump per try. */
static void
anx7625_power_cycle(void)
{
	static const uint8_t xtals[] = { XTAL_FRQ_27M, XTAL_FRQ_19M2 };
	int ld;

	ld = anx_wr(ANX_RX_P0, XTAL_FRQ_SEL, XTAL_FRQ_27M);
	anx7625_dump_boot_regs("at boot");
	/* maybe it just needs time: no reset at all, 5 s */
	ld = anx7625_ocm_wait(5000);
	printf("anx7625: slow wait, no reset: load status %#x\n", ld);
	if (ld >= 0 && (ld & 0x80))
		return;
	for (unsigned x = 0; x < nitems(xtals); x++)
		for (int t = 0; t < 3; t++) {
			ld = anx7625_power_try(xtals[x], 2000, 0);
			anx7625_dump_boot_regs("after try");
			if (ld >= 0 && (ld & 0x80))
				return;
		}
	/* last resort: coreboot-style slow power-on, 27 MHz only */
	for (int t = 0; t < 2; t++) {
		ld = anx7625_power_try(XTAL_FRQ_27M, 3000, 1);
		anx7625_dump_boot_regs("after slow");
		if (ld >= 0 && (ld & 0x80))
			return;
	}
}

/* read 32 bytes of the chip's flash (upstream anx7625_hdcp_key_probe) */
static void
anx7625_flash_dump(uint16_t fa)
{
	char line[160];
	int st = -1, n;

	anx_wr(ANX_RX_P0, 0x0f, fa >> 8);	/* FLASH_ADDR_HIGH */
	anx_wr(ANX_RX_P0, 0x10, fa & 0xff);	/* FLASH_ADDR_LOW */
	anx_wr(ANX_RX_P0, 0x31, 0);		/* FLASH_LEN: 32 - 1 */
	anx_wr(ANX_RX_P0, 0x32, 0x1f);
	anx_wr(ANX_RX_P0, 0x33, 1 << 1);	/* R_FLASH_RW_CTRL: read */
	for (int i = 0; i < 150; i++) {
		st = anx_rd(ANX_RX_P0, 0x05);
		if (st >= 0 && (st & 0x80))	/* FLASH_DONE */
			break;
		delay(2000);
	}
	n = snprintf(line, sizeof(line), "anx7625: flash %04x (st %#x):", fa,
	    st);
	for (int i = 0; i < 32; i++)
		n += snprintf(line + n, sizeof(line) - n, "%s%02x",
		    i % 8 ? "" : " ", anx_rd(ANX_RX_P0, 0x60 + i) & 0xff);
	printf("%s\n", line);
}

/* JEDEC ID read, if the flash controller groks RDID_READ_EN */
static void
anx7625_flash_rdid(void)
{
	int st;

	anx_wr(ANX_RX_P0, R_FLASH_RW_CTRL, RDID_READ_EN);
	for (int i = 0; i < 150; i++) {
		st = anx_rd(ANX_RX_P0, FLASH_LOAD_STA);
		if (st >= 0 && (st & 0x80))
			break;
		delay(2000);
	}
	printf("anx7625: flash rdid (st %#x, ctrl %#x):",
	    st, anx_rd(ANX_RX_P0, R_FLASH_RW_CTRL));
	for (int i = 0; i < 4; i++)
		printf(" %02x", anx_rd(ANX_RX_P0, 0x60 + i) & 0xff);
	printf("\n");
}

static void
anx7625_report(void)
{
	int ld = anx_rd(ANX_RX_P0, FLASH_LOAD_STA);

	if (ld < 0) {
		printf("anx7625: no answer at %#x\n", ANX_RX_P0);
		return;
	}
	printf("anx7625: firmware %s (load status %#x), version %02x%02x\n",
	    (ld & 0x80) ? "running" : "NOT loaded", ld,
	    anx_rd(ANX_RX_P0, OCM_FW_VERSION) & 0xff,
	    anx_rd(ANX_RX_P0, OCM_FW_REVERSION) & 0xff);
	int ss = anx_rd(ANX_RX_P0, SYSTEM_STSTUS);
	int cc = anx_rd(ANX_RX_P0, NEW_CC_STATUS);
	printf("anx7625: system status %#x (vconn %d, data role %s, hpd %d), "
	    "cc status %#x (%s), change int %#x\n", ss, (ss >> 2) & 1,
	    (ss & 0x20) ? "host" : "device", (ss >> 7) & 1, cc,
	    (cc & 0x0f) ? "cc1: normal" : (cc & 0xf0) ? "cc2: reverse" : "none",
	    anx_rd(ANX_RX_P0, INTERFACE_CHANGE_INT));
	/* TCPCI: vendor/product id, CC and power status */
	printf("anx7625: tcpc vid %02x%02x pid %02x%02x cc_status %#x "
	    "power_status %#x tcpc_ctrl %#x\n",
	    anx_rd(ANX_TCPC, 1) & 0xff, anx_rd(ANX_TCPC, 0) & 0xff,
	    anx_rd(ANX_TCPC, 3) & 0xff, anx_rd(ANX_TCPC, 2) & 0xff,
	    anx_rd(ANX_TCPC, 0x1d), anx_rd(ANX_TCPC, 0x1e),
	    anx_rd(ANX_TCPC, 0x19));
}

static int
qci2c_attach(struct device *self, struct fdt_attach_args *fa)
{
	int node = fa->fa_node, anx = 0, proto;
	struct fdt_reg reg;

	for (int c = OF_child(node); c; c = OF_peer(c))
		if (OF_is_compatible(c, "analogix,anx7625"))
			anx = c;
	if (anx == 0 || fdt_get_reg(fdt_node(node), 0, &reg))
		return -1;
	/* SE index from the address: 0x4a80000 + 0x4000 * n */
	int se = (int)((reg.addr - 0x4a80000) / 0x4000);
	if (se < 0 || se > 5 || qcgcc_qup_enable(se, 19200000) != 19200000) {
		printf("qci2c: SE%d clock failed\n", se);
		return -1;
	}
	qctlmm_apply_pinctrl(node, "default");
	i2c_base = pmap_mapdev(reg.addr, reg.size);
	proto = (rd(GENI_FW_REVISION_RO) >> 8) & 0xff;
	if (proto != GENI_PROTO_I2C) {
		printf("qci2c: SE%d runs protocol %d, not I2C\n", se, proto);
		i2c_base = 0;
		return -1;
	}
	/* as qcuart_hwinit: irqs cleared, io init, FIFO mode, 1 byte/word */
	wr(SE_GSI_EVENT_EN, 0);
	wr(GENI_M_IRQ_CLEAR, 0xffffffff);
	wr(GENI_S_IRQ_CLEAR, 0xffffffff);
	wr(SE_DMA_TX_IRQ_CLR, 0xffffffff);
	wr(SE_DMA_RX_IRQ_CLR, 0xffffffff);
	wr(SE_IRQ_EN, 0xffffffff);
	wr(GENI_CGC_CTRL, rd(GENI_CGC_CTRL) | 0x7f);
	wr(SE_DMA_GENERAL_CFG, rd(SE_DMA_GENERAL_CFG) | 0xf);
	wr(GENI_OUTPUT_CTRL, 0x7f);
	wr(GENI_FORCE_DEFAULT_REG, 1);
	wr(GENI_DMA_MODE_EN, rd(GENI_DMA_MODE_EN) & ~1U);
	wr(GENI_TX_PACKING_CFG0, 0xf);
	wr(GENI_TX_PACKING_CFG1, 0);
	wr(GENI_RX_PACKING_CFG0, 0xf);
	wr(GENI_RX_PACKING_CFG1, 0);
	wr(GENI_BYTE_GRAN, 0);
	wr(GENI_M_IRQ_EN, 0);			/* polled */
	/* 100 kHz from 19.2 MHz (Linux geni_i2c_clk_map_19p2mhz) */
	wr(GENI_SER_M_CLK_CFG, (7U << 4) | 1);
	wr(SE_I2C_SCL_COUNTERS, (10U << 20) | (12U << 10) | 26);
	printf("qci2c at %#llx: GENI I2C (SE%d)\n",
	    (unsigned long long)reg.addr, se);
	if (!cmdline_get("anxdebug"))
		return 0;
	if (cmdline_get("i2cscan"))
		i2c_probe_raw();
	if (cmdline_get("anxpin")) {
		/* do TLMM 44/45 reach the chip?  in reset it must not ACK,
		 * and a register written before must come back at default */
		anx_wr(ANX_RX_P0, XTAL_FRQ_SEL, 0x80);
		printf("anx7625: pin test: xtal_sel %#x before\n",
		    anx_rd(ANX_RX_P0, XTAL_FRQ_SEL));
		qctlmm_gpio_out(ANX_GPIO_RESET_N, 0);
		delay(20000);
		anx_last = -1;
		printf("anx7625: pin test: in reset, rx_p0 read %d\n",
		    anx_rd(ANX_RX_P0, 0));
		qctlmm_gpio_out(ANX_GPIO_POWER_EN, 0);
		delay(50000);
		anx_last = -1;
		printf("anx7625: pin test: powered off, rx_p0 read %d\n",
		    anx_rd(ANX_RX_P0, 0));
		qctlmm_gpio_out(ANX_GPIO_POWER_EN, 1);
		delay(11000);
		qctlmm_gpio_out(ANX_GPIO_RESET_N, 1);
		delay(11000);
		anx_last = -1;
		printf("anx7625: pin test: back, xtal_sel %#x r00 %#x\n",
		    anx_rd(ANX_RX_P0, XTAL_FRQ_SEL), anx_rd(ANX_RX_P0, 0));
	}
	if (cmdline_get("anxflash")) {
		static const uint16_t at[] = { 0x0000, 0x0020, 0x1000,
		    0x8000, 0x91a0 };
		for (unsigned i = 0; i < nitems(at); i++)
			anx7625_flash_dump(at[i]);
		anx7625_flash_rdid();
	}
	anx7625_report();
	if (cmdline_get("anxreset")) {
		/* its supplies (always-on in the Linux DT, so Linux turns
		 * them on; the firmware may not have) */
		qcrpm_supply_enable(anx, "vdd10");
		qcrpm_supply_enable(anx, "vdd18");
		anx7625_power_cycle();
		if (cmdline_get("i2cscan"))
			i2c_scan();
		anx7625_report();
	}
	return 0;
}

static const char *const qci2c_compat[] = { "qcom,geni-i2c", NULL };
static const struct cfdriver qci2c_cd = {
	"qci2c", qci2c_compat, sizeof(struct device), qci2c_attach,
	0, 6, CD_DEFER | CD_QUIET
};
DRIVER(qci2c_cd);
