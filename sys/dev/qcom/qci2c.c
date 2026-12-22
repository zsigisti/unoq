/*
 * Qualcomm GENI serial engine as an I2C master: polled FIFO mode, 100 kHz,
 * one byte per FIFO word.  Register use follows Linux i2c-qcom-geni.c.
 *
 * For now it serves the ANX7625 (USB-C port controller and DP bridge in
 * front of the UNO Q's USB-C connector): at attach it reports the chip's
 * firmware and Type-C state, read-only.
 */
#include <sys/systm.h>
#include <sys/endian.h>
#include <sys/timeout.h>
#include <machine/cpufunc.h>
#include <machine/pmap.h>
#include <dev/ofw/fdt.h>
#include <dev/ofw/openfirm.h>
#include <dev/qcom/qcom.h>

extern char *fdt_get_str(u_int32_t);	/* fdt.c, not in fdt.h */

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
int		qci2c_ready;	/* attach finished: the bus is safe to share */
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

/* dump every property of a DT node handle (debug: "anxdebug") */
static void
anx_dump_dt(int handle, const char *tag)
{
	void *node = fdt_node(handle);
	uint32_t *p;
	char *name;

	if (node == NULL || betoh32(*(uint32_t *)node) != FDT_NODE_BEGIN) {
		printf("anx7625: dt %s: no node\n", tag);
		return;
	}
	name = (char *)node + 4;
	printf("anx7625: dt %s '%s':\n", tag, name);
	/* past the NUL-terminated, 4-aligned node name; scan bytes, the
	 * name's last word need not start with a NUL */
	{
		char *np = name;
		while (*np)
			np++;
		p = (uint32_t *)(((uintptr_t)np + 4) & ~(uintptr_t)3);
	}
	while (betoh32(*p) == FDT_PROPERTY) {
		uint32_t len = betoh32(p[1]);
		char *pname = fdt_get_str(betoh32(p[2]));
		uint8_t *d = (uint8_t *)(p + 3);
		char line[220];
		int n = snprintf(line, sizeof(line), "  %s[%u]:",
		    pname ? pname : "?", len);

		for (uint32_t i = 0; i < len && i < 40 && n < 200; i++)
			n += snprintf(line + n, sizeof(line) - n, " %02x", d[i]);
		if (len > 40)
			n += snprintf(line + n, sizeof(line) - n, " ...");
		printf("%s\n", line);
		p = (uint32_t *)(((uintptr_t)(d + len) + 3) & ~(uintptr_t)3);
	}
}

/*
 * "anxswitch": sweep the ANX7625 crosspoint switch (TCPC_SWITCH_0/1 =
 * 0xB4/0xB5 on the TCPC slave) without the OCM firmware.  Linux writes
 * these to pick which of the two SS/DP lane pairs carries SuperSpeed per
 * plug orientation; the bits we sweep are 0/1 (DPTX pair) and 4/5 (SSRX/
 * SSTX pair) of each register.  Called from dwc3 attach ("anxswitch" on
 * the command line, SS PHY already up); a timeout does one combo per
 * step and watches the DWC3 GDBGLTSSM register for the link leaving
 * RX_DET.
 */
#define DWC3_GDBGLTSSM	0xc164
#define DWC3_DSTS	0xc70c
#define DWC3_DSTS_CONNECTSPD	7U
#define DWC3_DSTS_SUPERSPEED	4U	/* as dwc3.c */

static vaddr_t	dwc3_regs;
static struct	timeout anxsw_to;
static int	anxsw_i = -1;	/* -2: still waiting for the i2c */
static int	anxsw_wait;
static uint32_t anxsw_ltssm0;
static uint8_t	anxsw_saved[2];

static void	anxsweep_step(void *);
static void	anxsweep_begin(void);

void
anxsweep_start(void)
{
	if (!qci2c_ready) {
		/* dwc3 usually attaches before the GENI i2c; the sweep must
		 * not touch the bus while qci2c's own probe is mid-transfer */
		printf("anxsw: i2c not up yet, waiting\n");
		anxsw_i = -2;
		anxsw_wait = 0;
		timeout_set(&anxsw_to, anxsweep_step, NULL);
		timeout_add_msec(&anxsw_to, 250);
		return;
	}
	anxsweep_begin();
}

static void
anxsweep_begin(void)
{
	int t;
	struct fdt_reg dreg;

	if (i2c_base == 0) {
		printf("anxsw: no i2c, skipped\n");
		anxsw_i = -1;
		return;
	}
	t = fdt_find_compatible("snps,dwc3");
	if (t > 0 && fdt_get_reg(fdt_node(t), 0, &dreg) == 0)
		dwc3_regs = pmap_mapdev(dreg.addr, dreg.size);
	anxsw_i = 0;
	anxsw_saved[0] = anx_rd(ANX_TCPC, 0xb4) & 0xff;
	anxsw_saved[1] = anx_rd(ANX_TCPC, 0xb5) & 0xff;
	anxsw_ltssm0 = dwc3_regs ? mmio_read32(dwc3_regs + DWC3_GDBGLTSSM) : 0;
	printf("anxsw: sweep start, sw %02x/%02x, ltssm %#x, dsts %#x\n",
	    anxsw_saved[0], anxsw_saved[1], anxsw_ltssm0,
	    dwc3_regs ? mmio_read32(dwc3_regs + DWC3_DSTS) : 0);
	timeout_set(&anxsw_to, anxsweep_step, NULL);
	timeout_add_msec(&anxsw_to, 300);
}

/* combo index -> (reg0, reg1): ss pair in {0x20,0x10,0x00,0x30} first
 * (the plausible ones), then the remaining SS states; dp pair in
 * {0x00,0x01,0x02} (never both DP pairs).  144 combos, ~0.2 s each. */
static void
anxsweep_vals(int i, uint8_t *v0, uint8_t *v1)
{
	static const uint8_t ss_ord[] = { 0x20, 0x10, 0x00, 0x30 };
	static const uint8_t dp_ord[] = { 0x00, 0x01, 0x02 };
	int a, b, c, d;

	/* outer: ss0, ss1 (16), then dp0, dp1 (9) -> enumerate dp fastest? no:
	 * keep SS combos adjacent so a hit is found quickly */
	i %= 144;
	a = i / 36;			/* ss0 index 0..3 */
	b = (i / 9) % 4;		/* ss1 index 0..3 */
	c = (i / 3) % 3;		/* dp0 index 0..2 */
	d = i % 3;			/* dp1 index 0..2 */
	*v0 = ss_ord[a] | dp_ord[c];
	*v1 = ss_ord[b] | dp_ord[d];
}

static void
anxsweep_step(void *arg)
{
	uint8_t v0, v1;
	uint32_t lt, ds;
	int changed;

	if (anxsw_i == -2) {
		if (!qci2c_ready) {
			if (++anxsw_wait < 240) {
				timeout_set(&anxsw_to, anxsweep_step, NULL);
				timeout_add_msec(&anxsw_to, 250);
			} else {
				printf("anxsw: i2c never came up, giving up\n");
				anxsw_i = -1;
			}
			return;
		}
		anxsweep_begin();
		return;
	}
	if (anxsw_i < 0)
		return;
	if (anxsw_i >= 144) {
		(void)anx_wr(ANX_TCPC, 0xb4, anxsw_saved[0]);
		(void)anx_wr(ANX_TCPC, 0xb5, anxsw_saved[1]);
		printf("anxsw: sweep done (%d combos), restored %02x/%02x, "
		    "ltssm %#x\n", anxsw_i, anxsw_saved[0], anxsw_saved[1],
		    dwc3_regs ? mmio_read32(dwc3_regs + DWC3_GDBGLTSSM) : 0);
		anxsw_i = -1;
		return;
	}
	anxsweep_vals(anxsw_i, &v0, &v1);
	(void)anx_wr(ANX_TCPC, 0xb4, v0);
	(void)anx_wr(ANX_TCPC, 0xb5, v1);
	delay(100000);	/* delay() is usec: let the crossbar + LTSSM settle */
	lt = dwc3_regs ? mmio_read32(dwc3_regs + DWC3_GDBGLTSSM) : 0;
	ds = dwc3_regs ? mmio_read32(dwc3_regs + DWC3_DSTS) : 0;
	/* The ~15 s HS fallback also moves the LTSSM out of RX_DET, so an
	 * LTSSM change alone is not a hit: only DSTS reporting SuperSpeed
	 * means the crossbar actually passed the SS pairs. */
	changed = (ds & DWC3_DSTS_CONNECTSPD) == DWC3_DSTS_SUPERSPEED;
	printf("anxsw: #%d sw %02x/%02x (rd %02x/%02x) ltssm %#x dsts %#x%s\n",
	    anxsw_i, v0, v1, anx_rd(ANX_TCPC, 0xb4) & 0xff,
	    anx_rd(ANX_TCPC, 0xb5) & 0xff, lt, ds,
	    changed ? "  <-- SUPER SPEED" :
	    (lt & 0x1f) != (anxsw_ltssm0 & 0x1f) ? "  (ltssm moved)" : "");
	if (changed) {
		printf("anxsw: link may be up on sw %02x/%02x, holding\n",
		    v0, v1);
		anxsw_i = -1;
		return;
	}
	anxsw_i++;
	timeout_set(&anxsw_to, anxsweep_step, NULL);
	timeout_add_msec(&anxsw_to, 60);
}

/*
 * "anxprobe": board-exp-B.  The flash engine at 0x3f (7-bit) is the
 * mask ROM's own boot path and may be alive even though the OCM never
 * loads.  Everything below is read-only except a program of 32 x 0xFF
 * bytes (a no-op on NOR flash: programming can only clear bits, and
 * 0xFF clears none) and general instructions that cannot erase.
 */
#define FLASH_WRITE_BUF	0x11	/* 32 regs 0x11-0x30 */
#define FLASH_ADDR_L_REG 0x10
#define FLASH_LEN_H_REG	0x31
#define FLASH_LEN_L_REG	0x32
#define FLASH_RW_CTRL	0x33
#define  RW_FLASH_WRITE	0x01
#define  RW_FLASH_READ	0x02
#define  RW_WRITE_STATUS_EN 0x04
#define  RW_RDID_READ_EN	0x10
#define  RW_REMS_READ_EN	0x08
#define  RW_FLASH_ERASE_EN 0x20
#define  RW_GENERAL_INSTR 0x40
#define  RW_READ_DELAY	0x80
#define STATUS_REG_IN	0x34
#define REMS_READ_ADDR	0x35
#define GENERAL_INSTR_TYPE 0x36
#define  GI_WRITE_ENABLE	0x06
#define  GI_WRITE_DISABLE	0x04
#define  GI_DEEP_PD		0xb9
#define  GI_DEEP_PD_REL		0xab
#define FLASH_ERASE_TYPE	0x37
#define STATUS_REGISTER	0x38
#define MANUFACTURE_ID	0x39
#define DEVICE_ID	0x3a
#define MEM_TYPE	0x3b
#define CAPACITY	0x3c

static int
anx_sta_wait(int ms)
{
	int st = -1;

	for (int i = 0; i < ms; i++) {
		st = anx_rd(ANX_RX_P0, FLASH_LOAD_STA);
		if (st >= 0 && (st & 0x80))
			break;
		delay(1000);
	}
	return st;
}

static void
anx_buf_dump(const char *tag)
{
	char line[200];
	int n = snprintf(line, sizeof(line), "%s:", tag);

	for (int i = 0; i < 32; i++)
		n += snprintf(line + n, sizeof(line) - n, "%s%02x",
		    i % 8 ? "" : " ", anx_rd(ANX_RX_P0, 0x60 + i) & 0xff);
	printf("%s (sta %#x, ctrl %#x, stat38 %#x)\n", line,
	    anx_rd(ANX_RX_P0, FLASH_LOAD_STA),
	    anx_rd(ANX_RX_P0, FLASH_RW_CTRL),
	    anx_rd(ANX_RX_P0, STATUS_REGISTER));
}

/* one 32-byte flash read attempt; v selects the register encoding */
static void
anx_flash_try(uint16_t fa, int v)
{
	char tag[64];

	snprintf(tag, sizeof(tag), "anxprobe: flashread %04x v%d", fa, v);
	if (v == 1) {		/* spec-order addr: low byte to 0x0f */
		anx_wr(ANX_RX_P0, 0x0f, fa & 0xff);
		anx_wr(ANX_RX_P0, 0x10, fa >> 8);
	} else {		/* MI-2 note: high byte to 0x0f (as Linux/qci2c) */
		anx_wr(ANX_RX_P0, 0x0f, fa >> 8);
		anx_wr(ANX_RX_P0, 0x10, fa & 0xff);
	}
	if (v == 2) {		/* len field as a count, not count-1 */
		anx_wr(ANX_RX_P0, FLASH_LEN_H_REG, 0);
		anx_wr(ANX_RX_P0, FLASH_LEN_L_REG, 32);
	} else {
		anx_wr(ANX_RX_P0, FLASH_LEN_H_REG, 0);
		anx_wr(ANX_RX_P0, FLASH_LEN_L_REG, 31);
	}
	anx_wr(ANX_RX_P0, FLASH_RW_CTRL,
	    v == 3 ? (RW_FLASH_READ | RW_READ_DELAY) : RW_FLASH_READ);
	int st = anx_sta_wait(300);
	printf("anxprobe:   -> sta %#x\n", st);
	anx_buf_dump(tag);
}

/* quick op: set R_FLASH_RW_CTRL, poll FLASH_DONE 50 ms, return sta;
 * then print the first 8 bytes of the 0x60 window */
static int
anx_quick_op(uint8_t ctrl, const char *tag)
{
	char line[120];
	int st, n;

	(void)anx_wr(ANX_RX_P0, FLASH_RW_CTRL, ctrl);
	st = anx_sta_wait(50);
	n = snprintf(line, sizeof(line), "anxprobe: %s sta %#x buf:", tag, st);
	for (int i = 0; i < 8 && n < 100; i++)
		n += snprintf(line + n, sizeof(line) - n, " %02x",
		    anx_rd(ANX_RX_P0, 0x60 + i) & 0xff);
	printf("%s\n", line);
	return st;
}

static void
anx7625_probe(void)
{
	printf("anxprobe: reg dump 0x00-0x3f on %#x\n", ANX_RX_P0);
	for (int r = 0; r < 0x40; r += 8) {
		char line[140];
		int n = snprintf(line, sizeof(line), "anxprobe: %02x:", r);
		for (int i = 0; i < 8; i++)
			n += snprintf(line + n, sizeof(line) - n, " %02x",
			    anx_rd(ANX_RX_P0, r + i) & 0xff);
		printf("%s\n", line);
	}
	/* the OCM-side register file lives on the same slave past 0x3f
	 * (R_I2C_0/1 0x80/81, OCM_DEBUG_REG_8 0x88): dump it too, a
	 * clock/power gate for the flash engine may hide there */
	for (int r = 0x40; r < 0x90; r += 8) {
		char line[140];
		int n = snprintf(line, sizeof(line), "anxprobe: %02x:", r);
		for (int i = 0; i < 8; i++)
			n += snprintf(line + n, sizeof(line) - n, " %02x",
			    anx_rd(ANX_RX_P0, r + i) & 0xff);
		printf("%s\n", line);
	}

	/* I2C sweep: every 7-bit address that ACKs a reg-0 read,
	 * two passes so one NACK doesn't hide an address */
	for (int pass = 0; pass < 2; pass++) {
		char line[256];
		int n = snprintf(line, sizeof(line), "anxprobe: i2c ack%d:", pass);
		for (int a = 0x08; a < 0x78 && n < 240; a++) {
			int x = qci2c_readreg(a, 0);
			if (x < 0)
				x = qci2c_readreg(a, 0);	/* one retry */
			if (x >= 0)
				n += snprintf(line + n, sizeof(line) - n,
				    " %02x=%02x", a, x);
		}
		printf("%s\n", line);
	}

	/* do register writes to the flash engine actually stick?
	 * (0x33 readback already proved yes; check addr/len too) */
	(void)anx_wr(ANX_RX_P0, 0x0f, 0x12);
	(void)anx_wr(ANX_RX_P0, 0x10, 0x34);
	(void)anx_wr(ANX_RX_P0, FLASH_LEN_H_REG, 0x56);
	(void)anx_wr(ANX_RX_P0, FLASH_LEN_L_REG, 0x78);
	printf("anxprobe: wr-verify 0f %02x 10 %02x 31 %02x 32 %02x\n",
	    anx_rd(ANX_RX_P0, 0x0f) & 0xff, anx_rd(ANX_RX_P0, 0x10) & 0xff,
	    anx_rd(ANX_RX_P0, FLASH_LEN_H_REG) & 0xff,
	    anx_rd(ANX_RX_P0, FLASH_LEN_L_REG) & 0xff);

	/* boot-window race: the mask ROM drives the flash engine
	 * itself at reset; if the engine is only alive in that window
	 * an RDID issued right after reset release will answer.
	 * The I2C slave may NACK while the mask ROM is busy. */
	{
		static const int dly[] = { 500, 1000, 2000, 4000, 8000,
		    16000, 32000, 64000 };
		for (unsigned i = 0; i < nitems(dly); i++) {
			qctlmm_gpio_out(ANX_GPIO_RESET_N, 0);
			delay(20000);
			qctlmm_gpio_out(ANX_GPIO_RESET_N, 1);
			delay(dly[i]);
			anx_last = -1;
			char tag[48];
			snprintf(tag, sizeof(tag), "bootwin +%dus rdid", dly[i]);
			(void)anx_quick_op(RW_RDID_READ_EN, tag);
		}
	}
	/* did the mask ROM's own boot ever set FLASH_DONE? kick a
	 * boot retry and watch 0x05 for 2 s, every ms */
	(void)anx_wr(ANX_RX_P0, R_BOOT_RETRY, 0x00);
	{
		int last = -2;
		for (int i = 0; i < 2000; i++) {
			int s = anx_rd(ANX_RX_P0, FLASH_LOAD_STA);
			if (s != last) {
				printf("anxprobe: bootretry sta -> %#x at %dms\n",
				    s, i);
				last = s;
			}
			if (s >= 0 && (s & 0x80))
				break;
			delay(1000);
		}
	}

	/* flash read variants at offset 0 and the HDCP key offset */
	for (unsigned i = 0; i < 4; i++)
		anx_flash_try(0x0000, i);
	for (unsigned i = 0; i < 2; i++)
		anx_flash_try(0x91a0, i);

	/* JEDEC ID via RDID_READ_EN */
	anx_wr(ANX_RX_P0, FLASH_RW_CTRL, RW_RDID_READ_EN);
	int st = anx_sta_wait(300);
	printf("anxprobe: rdid sta %#x ctrl %#x\n", st,
	    anx_rd(ANX_RX_P0, FLASH_RW_CTRL));
	anx_buf_dump("anxprobe: rdid buf");

	/* JEDEC ID via REMS (REMS_READ_ADDR=0) */
	anx_wr(ANX_RX_P0, REMS_READ_ADDR, 0);
	anx_wr(ANX_RX_P0, FLASH_RW_CTRL, RW_REMS_READ_EN);
	st = anx_sta_wait(300);
	printf("anxprobe: rems sta %#x\n", st);
	anx_buf_dump("anxprobe: rems buf");

	/* manufacturer/device id regs may hold the last id read */
	printf("anxprobe: id regs mfr %#x dev %#x mem %#x cap %#x\n",
	    anx_rd(ANX_RX_P0, MANUFACTURE_ID), anx_rd(ANX_RX_P0, DEVICE_ID),
	    anx_rd(ANX_RX_P0, MEM_TYPE), anx_rd(ANX_RX_P0, CAPACITY));

	/* wake the flash from deep power-down, then WRITE_ENABLE and
	 * read the status register: WEL(bit1) proves the SPI flash is
	 * alive and listening.  No erase, no program. */
	anx_wr(ANX_RX_P0, FLASH_RW_CTRL, RW_GENERAL_INSTR);
	anx_wr(ANX_RX_P0, GENERAL_INSTR_TYPE, GI_DEEP_PD_REL);
	delay(2000);
	anx_wr(ANX_RX_P0, GENERAL_INSTR_TYPE, GI_WRITE_ENABLE);
	st = anx_sta_wait(100);
	printf("anxprobe: write-enable sta %#x, status38 %#x "
	    "(wip %d wel %d bp %02x)\n", st,
	    anx_rd(ANX_RX_P0, STATUS_REGISTER),
	    anx_rd(ANX_RX_P0, STATUS_REGISTER) & 1,
	    (anx_rd(ANX_RX_P0, STATUS_REGISTER) >> 1) & 1,
	    anx_rd(ANX_RX_P0, STATUS_REGISTER) & 0x7c);

	/* 7447 also resets the OCM via OCM_CTRL_0 (0x6e) bit6 and the
	 * "core" via R_I2C_0 (0x80) COL_CORE_RESET bit7.  On the 7625
	 * the same-numbered regs exist in the dump; try both resets,
	 * then the unprotect sequence (WRITE_STATUS_EN + status&0x43)
	 * and one more read. */
	{
		int c;
		(void)anx_wr(ANX_RX_P0, 0x6e, (anx_rd(ANX_RX_P0, 0x6e) & 0xff) | 0x40);
		delay(1000);
		(void)anx_wr(ANX_RX_P0, 0x6e, (anx_rd(ANX_RX_P0, 0x6e) & 0xff) & ~0x40);
		c = anx_rd(ANX_RX_P0, 0x80);
		(void)anx_wr(ANX_RX_P0, 0x80, (c < 0 ? 0 : c) | 0x80);
		delay(1000);
		(void)anx_wr(ANX_RX_P0, 0x80, (c < 0 ? 0 : c) & ~0x80);
	}
	delay(10000);
	anx_flash_try(0x0000, 0);
	/* write-status unprotect: STATUS_REGISTER_IN(0x34)=0x00 then
	 * WRITE_STATUS_EN, per 7447 flash_unprotect */
	(void)anx_wr(ANX_RX_P0, STATUS_REG_IN, 0x00);
	{
		int c = anx_rd(ANX_RX_P0, FLASH_RW_CTRL);
		(void)anx_wr(ANX_RX_P0, FLASH_RW_CTRL,
		    (c < 0 ? 0 : c) | RW_WRITE_STATUS_EN);
	}
	st = anx_sta_wait(300);
	printf("anxprobe: wrstatus sta %#x stat38 %#x\n", st,
	    anx_rd(ANX_RX_P0, STATUS_REGISTER));
	anx_flash_try(0x0000, 0);
	anx_flash_try(0x91a0, 0);

	/* ANX7447 flash_operation_init(), adapted to the 7625 map:
	 * 1. read a TCPC reg to wake the chip,
	 * 2. stop/reset the on-chip MCU (0x88 bit6 STOP_MAIN_OCM),
	 * 3. dummy flash read: wakes the SPI flash from deep
	 *    power-down and proves the engine runs.
	 * Then all ops use OR-ed control writes. */
	(void)anx_rd(ANX_TCPC, 0);
	delay(10000);
	(void)anx_wr(ANX_RX_P0, 0x88, 0x40);
	delay(1000);
	anx_wr(ANX_RX_P0, 0x0f, 0);
	anx_wr(ANX_RX_P0, FLASH_ADDR_L_REG, 0);
	anx_wr(ANX_RX_P0, FLASH_LEN_H_REG, 0);
	anx_wr(ANX_RX_P0, FLASH_LEN_L_REG, 31);
	{
		int c = anx_rd(ANX_RX_P0, FLASH_RW_CTRL);
		(void)anx_wr(ANX_RX_P0, FLASH_RW_CTRL,
		    (c < 0 ? 0 : c) | RW_FLASH_READ);
	}
	st = anx_sta_wait(500);
	printf("anxprobe: wake-read sta %#x stat38 %#x\n", st,
	    anx_rd(ANX_RX_P0, STATUS_REGISTER));
	anx_buf_dump("anxprobe: wake-read buf");
	/* and now with the engine (hopefully) awake: rdid + a real read */
	{
		int c = anx_rd(ANX_RX_P0, FLASH_RW_CTRL);
		(void)anx_wr(ANX_RX_P0, FLASH_RW_CTRL,
		    (c < 0 ? 0 : c) | RW_RDID_READ_EN);
	}
	st = anx_sta_wait(300);
	printf("anxprobe: rdid-wake sta %#x\n", st);
	anx_buf_dump("anxprobe: rdid-wake buf");
	anx_flash_try(0x0000, 0);
	anx_flash_try(0x91a0, 0);
	/* write-enable + status register, OR-style */
	{
		int c = anx_rd(ANX_RX_P0, FLASH_RW_CTRL);
		(void)anx_wr(ANX_RX_P0, FLASH_RW_CTRL,
		    (c < 0 ? 0 : c) | RW_GENERAL_INSTR);
	}
	(void)anx_wr(ANX_RX_P0, GENERAL_INSTR_TYPE, GI_WRITE_ENABLE);
	st = anx_sta_wait(300);
	printf("anxprobe: wen-wake sta %#x stat38 %#x\n", st,
	    anx_rd(ANX_RX_P0, STATUS_REGISTER));
	(void)anx_wr(ANX_RX_P0, GENERAL_INSTR_TYPE, GI_WRITE_DISABLE);

	/* XTAL_FRQ_SEL was never set on this boot: the mask ROM ran with
	 * whatever default, and every flash op so far used the 19.2 MHz
	 * setting while the board has a 27 MHz xtal.  The MI2 driver
	 * writes 0x80 (27M) right after power-on.  Re-run the key flash
	 * probes with the correct xtal. */
	(void)anx_wr(ANX_RX_P0, XTAL_FRQ_SEL, XTAL_FRQ_27M);
	delay(50000);
	printf("anxprobe: xtal now %#x\n", anx_rd(ANX_RX_P0, XTAL_FRQ_SEL));
	for (unsigned i = 0; i < 4; i++)
		anx_flash_try(0x0000, i);
	for (unsigned i = 0; i < 2; i++)
		anx_flash_try(0x91a0, i);
	anx_wr(ANX_RX_P0, FLASH_RW_CTRL, RW_RDID_READ_EN);
	st = anx_sta_wait(300);
	printf("anxprobe: rdid@27M sta %#x\n", st);
	anx_buf_dump("anxprobe: rdid@27M buf");
	anx_wr(ANX_RX_P0, FLASH_RW_CTRL, RW_REMS_READ_EN);
	st = anx_sta_wait(300);
	printf("anxprobe: rems@27M sta %#x\n", st);
	anx_buf_dump("anxprobe: rems@27M buf");
	anx_wr(ANX_RX_P0, FLASH_RW_CTRL, RW_GENERAL_INSTR);
	anx_wr(ANX_RX_P0, GENERAL_INSTR_TYPE, GI_WRITE_ENABLE);
	st = anx_sta_wait(100);
	printf("anxprobe: write-enable@27M sta %#x stat38 %#x\n", st,
	    anx_rd(ANX_RX_P0, STATUS_REGISTER));
	anx_wr(ANX_RX_P0, GENERAL_INSTR_TYPE, GI_WRITE_DISABLE);
	anx_wr(ANX_RX_P0, FLASH_RW_CTRL, 0);

	/* write-path smoke test: program 32 x 0xFF at flash 0x0000.
	 * On NOR this cannot change a single bit (program ANDs the
	 * cell with the data; 0xFF is the identity), so it exercises
	 * buf-load + FLASH_WRITE + status polling with zero risk.
	 * WEL must still be set, so WRITE_ENABLE again, no disable yet. */
	anx_wr(ANX_RX_P0, FLASH_RW_CTRL, RW_GENERAL_INSTR);
	anx_wr(ANX_RX_P0, GENERAL_INSTR_TYPE, GI_WRITE_ENABLE);
	delay(2000);
	for (int i = 0; i < 32; i++)
		(void)anx_wr(ANX_RX_P0, FLASH_WRITE_BUF + i, 0xff);
	anx_wr(ANX_RX_P0, 0x0f, 0);
	anx_wr(ANX_RX_P0, FLASH_ADDR_L_REG, 0);
	anx_wr(ANX_RX_P0, FLASH_LEN_H_REG, 0);
	anx_wr(ANX_RX_P0, FLASH_LEN_L_REG, 31);
	anx_wr(ANX_RX_P0, FLASH_RW_CTRL, RW_FLASH_WRITE);
	st = anx_sta_wait(500);
	printf("anxprobe: ff-write sta %#x status38 %#x ctrl %#x\n", st,
	    anx_rd(ANX_RX_P0, STATUS_REGISTER),
	    anx_rd(ANX_RX_P0, FLASH_RW_CTRL));
	/* second try with GENERAL_INSTRUCTION_EN set, in case the write
	 * path shares the general-instruction qualifier */
	anx_wr(ANX_RX_P0, FLASH_RW_CTRL, RW_GENERAL_INSTR | RW_FLASH_WRITE);
	st = anx_sta_wait(500);
	printf("anxprobe: ff-write+gi sta %#x status38 %#x ctrl %#x\n", st,
	    anx_rd(ANX_RX_P0, STATUS_REGISTER),
	    anx_rd(ANX_RX_P0, FLASH_RW_CTRL));
	anx_wr(ANX_RX_P0, GENERAL_INSTR_TYPE, GI_WRITE_DISABLE);
	anx_wr(ANX_RX_P0, FLASH_RW_CTRL, 0);
	anx_flash_try(0x0000, 0);	/* did the window change? */

	/* R_RAM_CTRL: mask ROM's "load OCM from flash to SRAM and run"
	 * path.  R_RAM_ADDR/LEN describe the image; try offset 0 and
	 * the leftover address the mask ROM left in regs 0x01/0x02
	 * (0xa0/0x02 -> 0x02a0 or 0xa002), watch
	 * BOOT_LOAD_DONE(6)/CRC_OK(5)/LOAD_DONE(4).  Last boot these
	 * reads returned 0xff: the slave stopped ACKing, which may
	 * mean the load actually started. */
	static const struct { uint16_t a, l; } ram[] = {
	    { 0x0000, 0x0400 }, { 0x0000, 0x1000 }, { 0x0000, 0x2000 },
	    { 0x02a0, 0x0400 }, { 0xa002, 0x0400 }, { 0x02a0, 0x8000 },
	    { 0x0000, 0xffff },
	};
	for (unsigned i = 0; i < nitems(ram); i++) {
		int seen = -1, nack = 0;
		anx_wr(ANX_RX_P0, R_RAM_ADDR_H, ram[i].a >> 8);
		anx_wr(ANX_RX_P0, R_RAM_ADDR_H + 1, ram[i].a & 0xff);
		anx_wr(ANX_RX_P0, R_RAM_LEN_H, ram[i].l >> 8);
		anx_wr(ANX_RX_P0, R_RAM_LEN_H + 1, ram[i].l & 0xff);
		anx_wr(ANX_RX_P0, FLASH_LOAD_STA, 0x01);	/* LOAD_START */
		for (int k = 0; k < 2000; k++) {
			st = anx_rd(ANX_RX_P0, FLASH_LOAD_STA);
			if (st < 0) {
				nack++;
			} else {
				if (st != seen) {
					printf("anxprobe:   ramload sta -> %#x"
					    " at %dms\n", st, k);
					seen = st;
				}
				if (st & 0x78)	/* done/crc/load/busy bits */
					break;
			}
			delay(1000);
		}
		printf("anxprobe: ramload a %#x len %#x final sta %#x "
		    "nack %d ver %02x%02x\n", ram[i].a, ram[i].l, seen, nack,
		    anx_rd(ANX_RX_P0, OCM_FW_VERSION) & 0xff,
		    anx_rd(ANX_RX_P0, OCM_FW_REVERSION) & 0xff);
	}
	/* did the slave come back? is the OCM alive now? */
	delay(200000);
	printf("anxprobe: post-ramload sta %#x ver %02x%02x tcpc %02x%02x\n",
	    anx_rd(ANX_RX_P0, FLASH_LOAD_STA),
	    anx_rd(ANX_RX_P0, OCM_FW_VERSION) & 0xff,
	    anx_rd(ANX_RX_P0, OCM_FW_REVERSION) & 0xff,
	    anx_rd(ANX_TCPC, 0) & 0xff, anx_rd(ANX_TCPC, 1) & 0xff);
	/* last resort: hardware power-cycle the ANX and see if the
	 * ramload persisted anything (fresh mask ROM boot) */
	qctlmm_gpio_out(ANX_GPIO_RESET_N, 0);
	delay(20000);
	qctlmm_gpio_out(ANX_GPIO_RESET_N, 1);
	delay(200000);
	anx_last = -1;
	printf("anxprobe: after ANX reset sta %#x ver %02x%02x\n",
	    anx_rd(ANX_RX_P0, FLASH_LOAD_STA),
	    anx_rd(ANX_RX_P0, OCM_FW_VERSION) & 0xff,
	    anx_rd(ANX_RX_P0, OCM_FW_REVERSION) & 0xff);
}

/*
 * "anxflashw" / "anxflasherase" / "anxflashprog" / "anxflashboot":
 * board-exp-C.  The write side of the 0x3f flash engine, which board-exp-B
 * never exercised beyond a 32x0xFF program (dead, sta stayed 0).  These
 * flags implement the full MI-2 sequence:
 *
 *   deep-PD release (0xAB) -> WRITE_ENABLE (GI 0x06) -> status38 WEL check
 *   program: 32-byte chunks into 0x11-0x30, addr 0x0f/0x10, len-1 in
 *     0x31/0x32, R_FLASH_RW_CTRL(0x33) FLASH_WRITE(bit0); poll 0x05.7
 *   erase:   FLASH_ERASE_TYPE(0x37) 0x20 sector / 0x52 block32k,
 *     R_FLASH_RW_CTRL FLASH_ERASE_EN(bit5); poll 0x05.7 (block ~2 s)
 *
 * GPIO_CTRL_1(0x48) bit3 FLASH_WP gates the SPI flash WP pin
 * (0=protected, 1=unprotected) and read 0 on this board - the probe
 * sets it before any write attempt.
 *
 * Ordering note: for GENERAL_INSTRUCTION the type byte (0x36) is written
 * BEFORE R_FLASH_RW_CTRL (0x33), matching the OCM's own sequence
 * (type reg then ctrl |= enable) seen in the Liberty disassembly.
 */
#define GPIO_CTRL_1	0x48
#define  FLASH_WP_BIT	0x08	/* 1 = WP pin released */

/* The vendor's firmware images (anx7625_ocm_mi2.c) are proprietary and are
 * not in the public repository; weak, so the kernel links without them. */
#define OCM_IMAGE	__attribute__((weak))
extern const uint8_t anx7625_ocm_main[] OCM_IMAGE;
extern const unsigned anx7625_ocm_main_len OCM_IMAGE;
extern const uint8_t anx7625_ocm_secure[] OCM_IMAGE;
extern const unsigned anx7625_ocm_secure_len OCM_IMAGE;

static int
anx7625_have_ocm(void)
{
	return &anx7625_ocm_main_len != NULL && &anx7625_ocm_secure_len != NULL;
}

/* MI-2 recovered/Flash.h: main OCM 0x1000-0x8fff, secure OCM
 * 0xa000-0xcfff.  This is the mask-ROM boot offset the vendor
 * burnhex flow programs. */
#define ANX_OCM_FLASH_BASE	0x1000
#define ANX_OCM_SECURE_BASE	0xa000

/* regs the MI-2 flash flow uses that board-exp-C didn't have yet */
#define R_DSC_CTRL_0	0x40	/* bit7 READ_STATUS_EN gates 0x38 reads */
#define  DSC_READ_STATUS_EN	0x80
#define OCM_RESET_REG	0x88	/* 0x40 = reset main OCM (vendor) */
#define SECURE_OCM_RESET_REG 0x80	/* on TX_P0 (0x70): 0 = reset */

/* snapshot of the registers that tell whether an op really ran */
static void
anx_fwstat(const char *tag, int st)
{
	printf("%s: sta05 %#x stat38 %#x(wip%d wel%d) ctrl33 %#x "
	    "gpio48 %#x\n", tag, st & 0xff,
	    anx_rd(ANX_RX_P0, STATUS_REGISTER) & 0xff,
	    (anx_rd(ANX_RX_P0, STATUS_REGISTER) >> 0) & 1,
	    (anx_rd(ANX_RX_P0, STATUS_REGISTER) >> 1) & 1,
	    anx_rd(ANX_RX_P0, R_FLASH_RW_CTRL) & 0xff,
	    anx_rd(ANX_RX_P0, GPIO_CTRL_1) & 0xff);
}

/* one single-byte SPI instruction via GENERAL_INSTRUCTION_EN */
static int
anx_flash_gi(uint8_t cmd, const char *tag)
{
	(void)anx_wr(ANX_RX_P0, GENERAL_INSTR_TYPE, cmd);
	delay(1000);
	{
		int c = anx_rd(ANX_RX_P0, R_FLASH_RW_CTRL);
		(void)anx_wr(ANX_RX_P0, R_FLASH_RW_CTRL,
		    (c < 0 ? 0 : c) | RW_GENERAL_INSTR);
	}
	int st = anx_sta_wait(500);
	anx_fwstat(tag, st);
	return st;
}

/* set flash addr regs; hi->0x0f/lo->0x10 is the Linux-proven order */
static void
anx_flash_addr(uint32_t fa)
{
	(void)anx_wr(ANX_RX_P0, 0x0f, (fa >> 8) & 0xff);
	(void)anx_wr(ANX_RX_P0, FLASH_ADDR_L_REG, fa & 0xff);
}

/* program one chunk of <=32 bytes at fa; page-safe: never crosses a
 * 256-byte NOR page boundary.  Returns FLASH_DONE status or -1. */
static int
anx_flash_program(uint32_t fa, const uint8_t *buf, int n, const char *tag)
{
	char t[64];

	if (n > 32)
		n = 32;
	if (((fa & 0xff) + n) > 0x100)
		n = 0x100 - (fa & 0xff);
	snprintf(t, sizeof(t), "%s prog %05x/%d", tag, fa, n);
	for (int i = 0; i < 32; i++)
		(void)anx_wr(ANX_RX_P0, FLASH_WRITE_BUF + i,
		    i < n ? buf[i] : 0xff);
	anx_flash_addr(fa);
	(void)anx_wr(ANX_RX_P0, FLASH_LEN_H_REG, 0);
	(void)anx_wr(ANX_RX_P0, FLASH_LEN_L_REG, n - 1);
	(void)anx_wr(ANX_RX_P0, R_FLASH_RW_CTRL, RW_FLASH_WRITE);
	int st = anx_sta_wait(2000);
	if (st < 0 || !(st & 0x80)) {
		anx_fwstat(t, st);
		return -1;
	}
	printf("%s: done sta %#x stat38 %#x\n", t, st & 0xff,
	    anx_rd(ANX_RX_P0, STATUS_REGISTER) & 0xff);
	return st;
}

/* sector (0x20) / block32k (0x52) / block64k (0xd8) erase at fa */
static int
anx_flash_erase(uint32_t fa, uint8_t etype, int wait_ms, const char *tag)
{
	char t[64];
	int st;

	snprintf(t, sizeof(t), "%s erase %05x t%02x", tag, fa, etype);
	anx_flash_addr(fa);
	(void)anx_wr(ANX_RX_P0, FLASH_LEN_H_REG, 0);
	(void)anx_wr(ANX_RX_P0, FLASH_LEN_L_REG, 0);
	(void)anx_wr(ANX_RX_P0, FLASH_ERASE_TYPE, etype);
	/* vendor erase_enable(): ctrl := FLASH_ERASE_EN exactly */
	(void)anx_wr(ANX_RX_P0, R_FLASH_RW_CTRL, RW_FLASH_ERASE_EN);
	/* poll FLASH_DONE ourselves: block erases take ~2 s */
	for (int i = 0; i < wait_ms; i++) {
		st = anx_rd(ANX_RX_P0, FLASH_LOAD_STA);
		if (st >= 0 && (st & 0x80))
			break;
		delay(1000);
	}
	anx_fwstat(t, st);
	return st;
}

/* WRITE_ENABLE; returns status38 so caller can check WEL(bit1) */
static int
anx_flash_write_enable(const char *tag)
{
	(void)anx_flash_gi(GI_WRITE_ENABLE, tag);
	delay(2000);
	return anx_rd(ANX_RX_P0, STATUS_REGISTER) & 0xff;
}

/*
 * Vendor flash_basic_config + flash_write_protection_disable
 * (recovered/Flash.c), the bits board-exp-C's probe lacked:
 *
 *  - XTAL_FRQ_SEL = 27 MHz: the flash engine ran on the 19.2 MHz
 *    default in every earlier test; the crystal is 27 MHz.
 *  - R_DSC_CTRL_0 bit7 READ_STATUS_EN: gates STATUS_REGISTER(0x38)
 *    reads - without it stat38 always reads 0x00, so WEL/WIP were
 *    never actually observable.
 *  - OCM resets (0x7e88=0x40, 0x70:0x80=0): the vendor resets both
 *    OCms before touching flash so a half-alive OCM can't interfere.
 *  - GPIO_CTRL_1 FLASH_WP=1 AND status-register write of 0x00
 *    (clears SRP0 + BP4-BP0 hardware protection), exactly the
 *    vendor's protection-disable sequence.
 */
static void
anx_flash_hw_prep(void)
{
	int g48, d40, st;

	(void)anx_wr(ANX_RX_P0, XTAL_FRQ_SEL, XTAL_FRQ_27M);
	d40 = anx_rd(ANX_RX_P0, R_DSC_CTRL_0);
	(void)anx_wr(ANX_RX_P0, R_DSC_CTRL_0,
	    (d40 < 0 ? 0 : d40) | DSC_READ_STATUS_EN);
	(void)anx_wr(ANX_RX_P0, OCM_RESET_REG, 0x40);
	(void)anx_wr(ANX_TX_P0, SECURE_OCM_RESET_REG, 0x00);
	delay(10000);
	g48 = anx_rd(ANX_RX_P0, GPIO_CTRL_1);
	(void)anx_wr(ANX_RX_P0, GPIO_CTRL_1,
	    (g48 < 0 ? 0 : g48) | FLASH_WP_BIT);
	/* status register := 0x00 (vendor flash_write_status_register) */
	(void)anx_flash_gi(GI_WRITE_ENABLE, "prep: wen");
	(void)anx_wr(ANX_RX_P0, STATUS_REG_IN, 0x00);
	(void)anx_wr(ANX_RX_P0, R_FLASH_RW_CTRL, RW_WRITE_STATUS_EN);
	st = anx_sta_wait(500);
	printf("prep: unprotect sta %#x stat38 %#x dsc40 %#x gpio48 %#x\n",
	    st & 0xff, anx_rd(ANX_RX_P0, STATUS_REGISTER) & 0xff,
	    anx_rd(ANX_RX_P0, R_DSC_CTRL_0) & 0xff,
	    anx_rd(ANX_RX_P0, GPIO_CTRL_1) & 0xff);
}

/* the whole probe: wake flash, unlock WP, WEN, then a 0xFF program at
 * 0x0000 (identity on NOR - cannot corrupt anything).  If FLASH_DONE
 * ever sets or stat38 WEL/WIP moves, the engine is alive. */
static void
anx7625_flashw_probe(void)
{
	int g48, st;

	anx_flash_hw_prep();
	printf("anxflashw: gpio48(before) %#x\n",
	    anx_rd(ANX_RX_P0, GPIO_CTRL_1) & 0xff);
	g48 = anx_rd(ANX_RX_P0, GPIO_CTRL_1);
	(void)anx_wr(ANX_RX_P0, GPIO_CTRL_1,
	    (g48 < 0 ? 0 : g48) | FLASH_WP_BIT);
	printf("anxflashw: gpio48(after) %#x\n",
	    anx_rd(ANX_RX_P0, GPIO_CTRL_1) & 0xff);
	/* wake the SPI flash out of deep power-down first */
	(void)anx_flash_gi(GI_DEEP_PD_REL, "anxflashw: dpd-rel");
	delay(5000);
	st = anx_flash_write_enable("anxflashw: wen");
	printf("anxflashw: after WEN stat38 %#x (wip %d wel %d)\n", st,
	    st & 1, (st >> 1) & 1);
	/* 0xFF program: both ctrl encodings, both addr byte orders */
	for (int v = 0; v < 2; v++) {
		uint32_t fa = 0x0000;
		if (v) {		/* reversed addr order, spec v0.5 */
			(void)anx_wr(ANX_RX_P0, 0x0f, fa & 0xff);
			(void)anx_wr(ANX_RX_P0, FLASH_ADDR_L_REG, fa >> 8);
		}
		for (int i = 0; i < 32; i++)
			(void)anx_wr(ANX_RX_P0, FLASH_WRITE_BUF + i, 0xff);
		(void)anx_wr(ANX_RX_P0, FLASH_LEN_H_REG, 0);
		(void)anx_wr(ANX_RX_P0, FLASH_LEN_L_REG, 31);
		(void)anx_wr(ANX_RX_P0, R_FLASH_RW_CTRL, RW_FLASH_WRITE);
		int s = anx_sta_wait(2000);
		anx_fwstat(v ? "anxflashw: ffprog rev-addr" :
		    "anxflashw: ffprog", s);
		(void)anx_wr(ANX_RX_P0, R_FLASH_RW_CTRL,
		    RW_GENERAL_INSTR | RW_FLASH_WRITE);
		s = anx_sta_wait(2000);
		anx_fwstat(v ? "anxflashw: ffprog+gi rev" :
		    "anxflashw: ffprog+gi", s);
		if (!v)
			anx_flash_addr(fa);	/* restore order */
	}
	(void)anx_wr(ANX_RX_P0, R_FLASH_RW_CTRL, 0);
	printf("anxflashw: probe done\n");
}

/* destructive: sector-erase the 13 sectors covering 0x1000-0xE000
 * (the candidate OCM region) then stop.  Only run after anxflashw
 * shows the engine alive. */
static void
anx7625_flasherase(void)
{
	int st;

	st = anx_flash_write_enable("anxflasherase: wen");
	printf("anxflasherase: stat38 %#x wel %d - aborting if 0\n", st,
	    (st >> 1) & 1);
	if (!(st & 0x02)) {
		printf("anxflasherase: WEL not set, engine dead - NOT erasing\n");
		return;
	}
	for (uint32_t a = ANX_OCM_FLASH_BASE; a < 0xe000; a += 0x1000) {
		st = anx_flash_erase(a, 0x20, 3000, "anxflasherase: sector");
		if (!(st >= 0 && (st & 0x80))) {
			printf("anxflasherase: sector %#x FAILED sta %#x - stop\n",
			    a, st);
			return;
		}
		/* WEL clears after each op; re-arm for the next sector */
		st = anx_flash_write_enable("anxflasherase: wen2");
		printf("anxflasherase: re-wen stat38 %#x wel %d\n", st,
		    (st >> 1) & 1);
		if (!(st & 0x02)) {
			printf("anxflasherase: WEL lost - stop\n");
			return;
		}
	}
	printf("anxflasherase: all sectors done\n");
}

/* erase the 4K sectors covering [base, base+len), then stream the
 * image in 32-byte chunks.  Aborts on the first failed op. */
static int
anx_flash_program_image(uint32_t base, const uint8_t *img, unsigned len,
    const char *tag)
{
	uint32_t fa = base;
	unsigned done = 0;
	int st;

	printf("%s: %u bytes at %#x\n", tag, len, base);
	for (uint32_t a = base; a < base + len; a += 0x1000) {
		st = anx_flash_erase(a, 0x20, 5000, tag);
		if (!(st >= 0 && (st & 0x80))) {
			printf("%s: erase %#x failed sta %#x - abort\n",
			    tag, a, st);
			return -1;
		}
		st = anx_flash_write_enable(tag);
		printf("%s: post-erase stat38 %#x wel %d\n", tag, st,
		    (st >> 1) & 1);
	}
	printf("%s: erase pass done, programming\n", tag);
	while (done < len) {
		unsigned room = 0x100 - (fa & 0xff);
		int n = len - done;
		if (n > 32)
			n = 32;
		if ((unsigned)n > room)
			n = room;
		st = anx_flash_program(fa, img + done, n, tag);
		if (st < 0) {
			/* maybe WEL was consumed: re-arm once and retry */
			st = anx_flash_write_enable(tag);
			if (st & 0x02) {
				st = anx_flash_program(fa, img + done, n,
				    "prog:retry");
			}
		}
		if (st < 0) {
			printf("%s: program %#x failed - abort\n", tag, fa);
			return -1;
		}
		fa += n;
		done += n;
		if ((done & 0x3fff) == 0 || done >= len)
			printf("%s: %u/%u\n", tag, done, len);
	}
	printf("%s: image done, final stat38 %#x\n", tag,
	    anx_rd(ANX_RX_P0, STATUS_REGISTER) & 0xff);
	return 0;
}

/* program the recovered MI-2 OCM images: main at 0x1000 (the
 * mask-ROM boot offset, 0x8000 bytes) and secure at 0xa000
 * (0x3000 bytes), exactly the vendor burnhex layout. */
static void
anx7625_flashprog(void)
{
	int st;

	if (!anx7625_have_ocm()) {
		printf("anxflashprog: no firmware images in this build\n");
		return;
	}
	anx_flash_hw_prep();
	/* refuse to touch flash unless WRITE_ENABLE really reached it */
	st = anx_flash_write_enable("anxflashprog: wen0");
	printf("anxflashprog: stat38 %#x wel %d\n", st, (st >> 1) & 1);
	if (!(st & 0x02)) {
		printf("anxflashprog: WEL not set - engine dead, abort\n");
		return;
	}
	if (anx_flash_program_image(ANX_OCM_FLASH_BASE, anx7625_ocm_main,
	    anx7625_ocm_main_len, "anxflashprog:main") < 0)
		return;
	if (anx_flash_program_image(ANX_OCM_SECURE_BASE, anx7625_ocm_secure,
	    anx7625_ocm_secure_len, "anxflashprog:secure") < 0)
		return;
	printf("anxflashprog: ALL DONE\n");
}

/* kick the boot and watch for the OCM: mask-ROM boot (boot-retry +
 * reset), then R_RAM_CTRL LOAD_START from the programmed offset.
 * Reports FLASH_LOAD_STA transitions, version regs and DWC3 LTSSM. */
static void
anx7625_flashboot(void)
{
	vaddr_t dwc3 = 0;
	struct fdt_reg dreg;
	int t;

	if (!anx7625_have_ocm()) {
		printf("anxflashboot: no firmware images in this build\n");
		return;
	}
	t = fdt_find_compatible("snps,dwc3");
	if (t > 0 && fdt_get_reg(fdt_node(t), 0, &dreg) == 0)
		dwc3 = pmap_mapdev(dreg.addr, dreg.size);

	/* 1. mask ROM boot, cheap kick first: boot-retry, 10 s watch */
	(void)anx_wr(ANX_RX_P0, R_BOOT_RETRY, 0x00);
	{
		int last = -2;
		for (int i = 0; i < 10000; i++) {
			int s = anx_rd(ANX_RX_P0, FLASH_LOAD_STA);
			if (s != last) {
				printf("anxflashboot: sta -> %#x at %dms\n",
				    s, i);
				last = s;
			}
			if (s >= 0 && (s & 0x80))
				break;
			delay(1000);
		}
	}
	printf("anxflashboot: after retry sta %#x ver %02x%02x\n",
	    anx_rd(ANX_RX_P0, FLASH_LOAD_STA),
	    anx_rd(ANX_RX_P0, OCM_FW_VERSION) & 0xff,
	    anx_rd(ANX_RX_P0, OCM_FW_REVERSION) & 0xff);

	/* 2. real mask-ROM boot: full GPIO power cycle at 27 MHz.
	 * This is the moment the mask ROM scans flash for the OCM
	 * image we just programmed at 0x1000. */
	if (!((anx_rd(ANX_RX_P0, FLASH_LOAD_STA) & 0xff) & 0x80)) {
		int ld = anx7625_power_try(XTAL_FRQ_27M, 10000, 0);
		printf("anxflashboot: after power-cycle sta %#x ver %02x%02x\n",
		    ld, anx_rd(ANX_RX_P0, OCM_FW_VERSION) & 0xff,
		    anx_rd(ANX_RX_P0, OCM_FW_REVERSION) & 0xff);
	}

	/* 3. ramload from the programmed offset, if mask boot failed */
	if (!((anx_rd(ANX_RX_P0, FLASH_LOAD_STA) & 0xff) & 0x80)) {
		int last = -2, seen = 0;
		(void)anx_wr(ANX_RX_P0, R_RAM_ADDR_H,
		    ANX_OCM_FLASH_BASE >> 8);
		(void)anx_wr(ANX_RX_P0, R_RAM_ADDR_H + 1,
		    ANX_OCM_FLASH_BASE & 0xff);
		(void)anx_wr(ANX_RX_P0, R_RAM_LEN_H,
		    anx7625_ocm_main_len >> 8);
		(void)anx_wr(ANX_RX_P0, R_RAM_LEN_H + 1,
		    anx7625_ocm_main_len & 0xff);
		(void)anx_wr(ANX_RX_P0, FLASH_LOAD_STA, 0x01);
		for (int i = 0; i < 10000; i++) {
			int s = anx_rd(ANX_RX_P0, FLASH_LOAD_STA);
			if (s >= 0) {
				if (s != last) {
					printf("anxflashboot: ramload sta "
					    "-> %#x at %dms\n", s, i);
					last = s;
					seen = 1;
				}
				if (s & 0x78)
					break;
			}
			delay(1000);
		}
		if (!seen)
			printf("anxflashboot: ramload slave silent 10 s\n");
	}
	printf("anxflashboot: final sta %#x ver %02x%02x "
	    "tcpc %02x%02x ltssm %#x dsts %#x\n",
	    anx_rd(ANX_RX_P0, FLASH_LOAD_STA),
	    anx_rd(ANX_RX_P0, OCM_FW_VERSION) & 0xff,
	    anx_rd(ANX_RX_P0, OCM_FW_REVERSION) & 0xff,
	    anx_rd(ANX_TCPC, 0) & 0xff, anx_rd(ANX_TCPC, 1) & 0xff,
	    dwc3 ? mmio_read32(dwc3 + DWC3_GDBGLTSSM) : 0,
	    dwc3 ? mmio_read32(dwc3 + DWC3_DSTS) : 0);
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
	if (!cmdline_get("anxdebug")) {
		qci2c_ready = 1;
		return 0;
	}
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
	if (cmdline_get("anxdebug")) {
		anx_dump_dt(anx, "anx7625");
		anx_dump_dt(OF_parent(anx), "parent");
		anx_dump_dt(node, "i2c");
	}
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
	if (cmdline_get("anxprobe"))
		anx7625_probe();
	if (cmdline_get("anxflashw"))
		anx7625_flashw_probe();
	if (cmdline_get("anxflasherase"))
		anx7625_flasherase();
	if (cmdline_get("anxflashprog"))
		anx7625_flashprog();
	if (cmdline_get("anxflashboot"))
		anx7625_flashboot();
	qci2c_ready = 1;
	return 0;
}

static const char *const qci2c_compat[] = { "qcom,geni-i2c", NULL };
static const struct cfdriver qci2c_cd = {
	"qci2c", qci2c_compat, sizeof(struct device), qci2c_attach,
	0, 6, CD_DEFER | CD_QUIET
};
DRIVER(qci2c_cd);
