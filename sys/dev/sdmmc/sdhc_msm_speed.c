/*
 * Qualcomm SDHCI (sdhci-msm v5): move the eMMC from the firmware's
 * high-speed 8-bit SDR bus (48 MHz here) to HS400, HS200 or DDR52.
 *
 * The card side is the JEDEC eMMC 5.1 sequence (CMD6 writes to
 * HS_TIMING [185] and BUS_WIDTH [183], CMD21 tuning); the host side is
 * Qualcomm's: the SDCLK comes from the GCC SDCC apps clock, never from
 * the SDHCI divider (written 0); above 100 MHz the read sampling point
 * comes from a DLL whose output phase is tuned with CMD21; DDR modes
 * run the core at twice the card clock; HS400 additionally selects
 * MCLK/2 and the HS400 input mode in VENDOR_SPEC and calibrates the
 * DDR DLL.  Register layout and the DLL/power-IRQ protocol follow
 * Linux's sdhci-msm.c, the only description of this hardware there is.
 *
 * Every attempt starts and, when it fails, ends in the firmware's mode
 * (HS, 8-bit SDR, 48-50 MHz): a failed HS400 falls back to HS200, then
 * DDR52, then the firmware's mode.  A mode only counts once the card
 * answers CMD13 in transfer state without a switch error and EXT_CSD
 * reads back identical (CRC-checked, 512 bytes at the new speed).
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <machine/cpufunc.h>
#include <dev/ofw/openfirm.h>
#include <dev/qcom/qcom.h>
#include <dev/sdmmc/sdhcreg.h>
#include <dev/sdmmc/sdhcvar.h>

/* sdhci-msm v5 vendor registers, in the hc register space */
#define MSM_DLL_CONFIG		0x200
#define  DLL_CMD_DAT_TRACK_SEL	(1U << 0)
#define  DLL_EN			(1U << 16)
#define  DLL_CDR_EN		(1U << 17)
#define  DLL_CK_OUT_EN		(1U << 18)
#define  DLL_CDR_EXT_EN		(1U << 19)
#define  DLL_CDR_SELEXT_SHIFT	20
#define  DLL_CDR_SELEXT_MASK	(0xfU << 20)
#define  DLL_PDN		(1U << 29)
#define  DLL_RST		(1U << 30)
#define MSM_DLL_STATUS		0x208
#define  DLL_LOCK		(1U << 7)
#define  DDR_DLL_LOCK		(1U << 11)
#define MSM_VENDOR_SPEC		0x20c
#define  VS_CLK_PWRSAVE		(1U << 1)
#define  VS_MCLK_SEL_DFLT	(2U << 8)
#define  VS_MCLK_SEL_HS400	(3U << 8)
#define  VS_MCLK_SEL_MASK	(3U << 8)
#define  VS_PAD_PWR_SWITCH_EN	(1U << 15)
#define  VS_PAD_PWR_SWITCH	(1U << 16)	/* pads at 1.8 V */
#define  VS_SELECT_IN_EN	(1U << 18)
#define  VS_SELECT_IN_HS400	(6U << 19)
#define  VS_SELECT_IN_MASK	(7U << 19)
#define MSM_PWRCTL_STATUS	0x240
#define MSM_PWRCTL_CLEAR	0x248
#define MSM_PWRCTL_CTL		0x24c
#define  PWR_BUS_OFF		(1U << 0)	/* status bits */
#define  PWR_BUS_ON		(1U << 1)
#define  PWR_IO_LOW		(1U << 2)
#define  PWR_IO_HIGH		(1U << 3)
#define  PWR_BUS_SUCCESS	(1U << 0)	/* ctl (ack) bits */
#define  PWR_IO_SUCCESS		(1U << 2)
#define MSM_VENDOR_SPEC3	0x250
#define  VS3_PWRSAVE_DLL	(1U << 3)
#define MSM_DLL_CONFIG_2	0x254
#define  DLL2_DDR_CAL_EN	(1U << 0)
#define  DLL2_MCLK_SHIFT	10
#define  DLL2_MCLK_MASK		(0xffU << 10)
#define  DLL2_FLL_CYCLE_CNT	(1U << 18)
#define  DLL2_CLOCK_DISABLE	(1U << 21)
#define MSM_DLL_CONFIG_3	0x258
#define MSM_DDR_CONFIG		0x25c
#define MSM_MCI_VERSION		0x318
#define MSM_DLL_USR_CTL		0x388

#define XO_HZ			19200000U
#define MMC_SEND_TUNING_HS200	21

/* EXT_CSD */
#define EXT_BUS_WIDTH		183
#define  BUS_8			2
#define  BUS_8_DDR		6
#define EXT_HS_TIMING		185
#define  TIMING_HS		1
#define  TIMING_HS200		2
#define  TIMING_HS400		3
#define EXT_CARD_TYPE		196
#define  CT_DDR52		0x04	/* 1.8/3 V */
#define  CT_HS200_18		0x10
#define  CT_HS400_18		0x40

/* host timing, as far as set_uhs() cares */
enum { T_HS, T_DDR52, T_HS200, T_HS400 };

/* JEDEC eMMC tuning block, 8-bit bus (CMD21) */
static const uint8_t tuning8[128] = {
	0xff, 0xff, 0x00, 0xff, 0xff, 0xff, 0x00, 0x00,
	0xff, 0xff, 0xcc, 0xcc, 0xcc, 0x33, 0xcc, 0xcc,
	0xcc, 0x33, 0x33, 0xcc, 0xcc, 0xcc, 0xff, 0xff,
	0xff, 0xee, 0xff, 0xff, 0xff, 0xee, 0xee, 0xff,
	0xff, 0xff, 0xdd, 0xff, 0xff, 0xff, 0xdd, 0xdd,
	0xff, 0xff, 0xff, 0xbb, 0xff, 0xff, 0xff, 0xbb,
	0xbb, 0xff, 0xff, 0xff, 0x77, 0xff, 0xff, 0xff,
	0x77, 0x77, 0xff, 0x77, 0xbb, 0xdd, 0xee, 0xff,
	0xff, 0xff, 0xff, 0x00, 0xff, 0xff, 0xff, 0x00,
	0x00, 0xff, 0xff, 0xcc, 0xcc, 0xcc, 0x33, 0xcc,
	0xcc, 0xcc, 0x33, 0x33, 0xcc, 0xcc, 0xcc, 0xff,
	0xff, 0xff, 0xee, 0xff, 0xff, 0xff, 0xee, 0xee,
	0xff, 0xff, 0xff, 0xdd, 0xff, 0xff, 0xff, 0xdd,
	0xdd, 0xff, 0xff, 0xff, 0xbb, 0xff, 0xff, 0xff,
	0xbb, 0xbb, 0xff, 0xff, 0xff, 0x77, 0xff, 0xff,
	0xff, 0x77, 0x77, 0xff, 0x77, 0xbb, 0xdd, 0xee,
};

struct msm {
	struct sdhc	*s;
	uint32_t	rca;		/* 0: unknown, no CMD13 checks */
	int		lpp14;		/* 14lpp DLL reset sequence */
	int		tassadar;	/* SDCC 5.1 DLL user control */
	uint32_t	dll_cfg, ddr_cfg;	/* from the device tree */
	uint32_t	card_hz;	/* card clock asked for */
	uint32_t	gcc_hz;		/* SDCC apps clock got */
	int		phase;		/* tuned DLL phase, -1 none */
	int		tuned;
	uint8_t		buf[512];
};

static inline uint32_t
r4(struct msm *m, int r)
{
	return mmio_read32(m->s->base + r);
}

static inline void
w4(struct msm *m, int r, uint32_t v)
{
	mmio_write32(m->s->base + r, v);
}

static inline uint16_t
r2(struct msm *m, int r)
{
	return *(volatile uint16_t *)(m->s->base + r);
}

static inline void
w2(struct msm *m, int r, uint16_t v)
{
	*(volatile uint16_t *)(m->s->base + r) = v;
}

static void
set4(struct msm *m, int r, uint32_t set, uint32_t clr)
{
	w4(m, r, (r4(m, r) & ~clr) | set);
}

static int
poll4(struct msm *m, int r, uint32_t mask, uint32_t want, int us)
{
	for (int i = 0; i < us; i++) {
		if ((r4(m, r) & mask) == want)
			return 0;
		delay(1);
	}
	return ETIMEDOUT;
}

/* ---- card side ---- */

static int
card_status(struct msm *m)
{
	uint32_t r[4];
	int err;

	if (m->rca == 0)
		return 0;
	for (int i = 0; i < 3; i++) {
		err = sdhc_cmd(m->s, MMC_SEND_STATUS, m->rca << 16,
		    CMD_RESP_48 | CMD_CRC | CMD_INDEX, r);
		if (err)
			continue;
		if (r[0] & (1U << 7))		/* SWITCH_ERROR */
			return EINVAL;
		if (((r[0] >> 9) & 0xf) == 4)	/* tran */
			return 0;
		delay(100);
	}
	return EIO;
}

/* CMD6 write-byte; busy on DAT0 ends it (R1b). */
static int
card_switch(struct msm *m, int index, int value)
{
	int err = EIO;

	for (int i = 0; i < 3 && err; i++)
		err = sdhc_cmd(m->s, MMC_SWITCH, (3U << 24) |
		    ((uint32_t)index << 16) | ((uint32_t)value << 8) | 1,
		    CMD_RESP_48_BUSY | CMD_CRC | CMD_INDEX, NULL);
	return err;
}

/* The firmware gave the card an address; find it (CMD13 answers). */
static void
find_rca(struct msm *m)
{
	uint32_t r[4];

	for (uint32_t rca = 1; rca <= 4; rca++)
		if (sdhc_cmd(m->s, MMC_SEND_STATUS, rca << 16,
		    CMD_RESP_48 | CMD_CRC | CMD_INDEX, r) == 0) {
			m->rca = m->s->rca = rca;
			return;
		}
	m->rca = 0;
}

/* ---- host side ---- */

/*
 * SDCLK: stop it, set the GCC rate (card clock x mult; DDR modes run
 * the core at twice the card clock), divider 0, start it again.
 */
static void
set_clock(struct msm *m, uint32_t card_hz, int mult)
{
	m->card_hz = card_hz;
	w2(m, SDHC_CLOCK_CTL, 0);
	m->gcc_hz = qcgcc_sdcc_rate(m->s->sdcc, card_hz * mult);
	w2(m, SDHC_CLOCK_CTL, CLK_INT_EN);
	for (int i = 0; i < 20000 && !(r2(m, SDHC_CLOCK_CTL) &
	    CLK_INT_STABLE); i++)
		delay(1);
	w2(m, SDHC_CLOCK_CTL, CLK_INT_EN | CLK_SD_EN);
	delay(10);
}

static void
select_default(struct msm *m)
{
	set4(m, MSM_VENDOR_SPEC3, 0, VS3_PWRSAVE_DLL);
	set4(m, MSM_VENDOR_SPEC, VS_MCLK_SEL_DFLT, VS_MCLK_SEL_MASK);
	set4(m, MSM_VENDOR_SPEC, 0, VS_SELECT_IN_EN | VS_SELECT_IN_MASK);
	__asm volatile("dsb sy" ::: "memory");
}

/* HS400: DLL input is the free running MCLK/2; after tuning, HS400 in. */
static void
select_hs400(struct msm *m)
{
	set4(m, MSM_VENDOR_SPEC, VS_MCLK_SEL_HS400, VS_MCLK_SEL_MASK);
	if (m->tuned)
		set4(m, MSM_VENDOR_SPEC, VS_SELECT_IN_HS400 | VS_SELECT_IN_EN,
		    VS_SELECT_IN_MASK);
	__asm volatile("dsb sy" ::: "memory");
}

static void
dll_off(struct msm *m)
{
	set4(m, MSM_DLL_CONFIG, DLL_RST, 0);
	set4(m, MSM_DLL_CONFIG, DLL_PDN, 0);
}

static int
dll_init(struct msm *m)
{
	uint32_t c;

	set4(m, MSM_VENDOR_SPEC, 0, VS_CLK_PWRSAVE);
	if (m->dll_cfg)
		w4(m, MSM_DLL_CONFIG, m->dll_cfg);
	if (m->lpp14) {
		set4(m, MSM_DLL_CONFIG, 0, DLL_CK_OUT_EN);
		set4(m, MSM_DLL_CONFIG_2, DLL2_CLOCK_DISABLE, 0);
	}
	set4(m, MSM_DLL_CONFIG, DLL_RST, 0);
	set4(m, MSM_DLL_CONFIG, DLL_PDN, 0);
	if (m->lpp14) {
		/* MCLK in XO periods: x8 with the long FLL cycle, else x4 */
		uint64_t n = (uint64_t)m->card_hz *
		    ((r4(m, MSM_DLL_CONFIG_2) & DLL2_FLL_CYCLE_CNT) ? 8 : 4);
		c = (uint32_t)((n + XO_HZ / 2) / XO_HZ);
		set4(m, MSM_DLL_CONFIG_2, c << DLL2_MCLK_SHIFT,
		    DLL2_MCLK_MASK);
		delay(5);
	}
	set4(m, MSM_DLL_CONFIG, 0, DLL_RST);
	set4(m, MSM_DLL_CONFIG, 0, DLL_PDN);
	if (m->lpp14)
		set4(m, MSM_DLL_CONFIG_2, 0, DLL2_CLOCK_DISABLE);
	if (m->tassadar) {
		/* POR value | fine tune | lock status | bias ok */
		w4(m, MSM_DLL_USR_CTL, 0x10800 | (1U << 27) | (1U << 26) |
		    (1U << 29));
		set4(m, MSM_DLL_CONFIG_3, m->gcc_hz < 150000000 ? 0x08 : 0x10,
		    0xff);
	}
	set4(m, MSM_DLL_CONFIG, DLL_EN, 0);
	set4(m, MSM_DLL_CONFIG, DLL_CK_OUT_EN, 0);
	return poll4(m, MSM_DLL_STATUS, DLL_LOCK, DLL_LOCK, 50);
}

static int
dll_phase(struct msm *m, int phase)
{
	static const uint8_t grey[16] = {
		0x0, 0x1, 0x3, 0x2, 0x6, 0x7, 0x5, 0x4,
		0xc, 0xd, 0xf, 0xe, 0xa, 0xb, 0x9, 0x8
	};

	set4(m, MSM_DLL_CONFIG, DLL_CDR_EXT_EN | DLL_EN,
	    DLL_CDR_EN | DLL_CK_OUT_EN);
	if (poll4(m, MSM_DLL_CONFIG, DLL_CK_OUT_EN, 0, 50))
		return ETIMEDOUT;
	set4(m, MSM_DLL_CONFIG, (uint32_t)grey[phase] << DLL_CDR_SELEXT_SHIFT,
	    DLL_CDR_SELEXT_MASK);
	set4(m, MSM_DLL_CONFIG, DLL_CK_OUT_EN, 0);
	if (poll4(m, MSM_DLL_CONFIG, DLL_CK_OUT_EN, DLL_CK_OUT_EN, 50))
		return ETIMEDOUT;
	set4(m, MSM_DLL_CONFIG, DLL_CDR_EN, DLL_CDR_EXT_EN);
	return 0;
}

/*
 * Host Control 2 bus-speed field for the timing (eMMC HS200/HS400 use
 * the SDR104 code, DDR52 the DDR50 one).  At or below 100 MHz the
 * controller samples with a fixed feedback clock: no SDR104 code and
 * the DLL off.  HS400 above 100 MHz: DDR DLL calibration.
 */
static int
set_uhs(struct msm *m, int timing)
{
	uint16_t hc2 = r2(m, SDHC_HOST_CTL2) & ~HC2_UHS_MASK;

	if (timing == T_HS200 || timing == T_HS400)
		hc2 |= HC2_UHS_SDR104;
	else if (timing == T_DDR52)
		hc2 |= HC2_UHS_DDR50;
	if (m->card_hz <= 100000000) {
		if (timing == T_HS200 || timing == T_HS400)
			hc2 &= ~HC2_UHS_MASK;
		dll_off(m);
	}
	w2(m, SDHC_HOST_CTL2, hc2);
	return 0;
}

/* HS400 DLL: reset, the tuned phase, then CM DLL SDC4 calibration. */
static int
hs400_calibrate(struct msm *m)
{
	int err;

	if ((err = dll_init(m)) != 0 || (err = dll_phase(m, m->phase)) != 0)
		return err;
	set4(m, MSM_DLL_CONFIG, DLL_CMD_DAT_TRACK_SEL, 0);
	w4(m, MSM_DDR_CONFIG, m->ddr_cfg);
	set4(m, MSM_DLL_CONFIG_2, DLL2_DDR_CAL_EN, 0);
	if ((err = poll4(m, MSM_DLL_STATUS, DDR_DLL_LOCK, DDR_DLL_LOCK,
	    1000)) != 0)
		return err;
	if (!m->lpp14)
		set4(m, MSM_VENDOR_SPEC3, VS3_PWRSAVE_DLL, 0);
	__asm volatile("dsb sy" ::: "memory");
	return 0;
}

/*
 * 1.8 V signalling.  The rail (VCCQ, L14A) is 1.8 V on this board;
 * the controller only has to be told.  Writing the HC2 bit raises a
 * power-control event the driver must acknowledge (no interrupt
 * handler here: polled).  Pads go to their 1.8 V setting.
 */
static void
pwr_ack(struct msm *m)
{
	uint32_t st = r4(m, MSM_PWRCTL_STATUS) & 0xf, ack = 0;

	if (st == 0)
		return;
	for (int i = 0; i < 10 && (r4(m, MSM_PWRCTL_STATUS) & st); i++) {
		w4(m, MSM_PWRCTL_CLEAR, st);
		delay(10);
	}
	if (st & (PWR_BUS_ON | PWR_BUS_OFF))
		ack |= PWR_BUS_SUCCESS;
	if (st & (PWR_IO_LOW | PWR_IO_HIGH))
		ack |= PWR_IO_SUCCESS;
	w4(m, MSM_PWRCTL_CTL, ack);
}

static int
signal_180(struct msm *m)
{
	set4(m, MSM_VENDOR_SPEC, VS_PAD_PWR_SWITCH_EN | VS_PAD_PWR_SWITCH, 0);
	if (r2(m, SDHC_HOST_CTL2) & HC2_VDD_180)
		return 0;
	pwr_ack(m);				/* anything stale */
	w2(m, SDHC_HOST_CTL2, r2(m, SDHC_HOST_CTL2) | HC2_VDD_180);
	for (int i = 0; i < 10000 &&
	    !(r4(m, MSM_PWRCTL_STATUS) & PWR_IO_LOW); i++)
		delay(1);
	pwr_ack(m);
	delay(5000);
	return (r2(m, SDHC_HOST_CTL2) & HC2_VDD_180) ? 0 : EIO;
}

/* ---- tuning ---- */

static int
tuning_ok(struct msm *m)
{
	if (sdhc_read_block(m->s, MMC_SEND_TUNING_HS200, 0, m->buf, 128))
		return 0;
	return memcmp(m->buf, tuning8, sizeof(tuning8)) == 0;
}

/*
 * Of the passing phases, the longest run (circular: 15 wraps to 0);
 * three quarters into it, like Linux, so the sampling point keeps more
 * margin on the side where reads start failing as the chip warms.
 */
static int
pick_phase(const int *ok)
{
	int best = -1, bestlen = 0;

	for (int st = 0; st < 16; st++) {
		int len = 0;
		if (!ok[st] || ok[(st + 15) % 16])
			continue;		/* not the start of a run */
		while (len < 16 && ok[(st + len) % 16])
			len++;
		if (len > bestlen) {
			bestlen = len;
			best = st;
		}
	}
	if (best < 0)
		return -1;
	int i = bestlen * 3 / 4;
	if (i)
		i--;
	return (best + i) % 16;
}

static int
tune(struct msm *m)
{
	int ok[16], n = 0, err;

	for (int tries = 0; tries < 10; tries++) {
		if ((err = dll_init(m)) != 0)
			return err;
		n = 0;
		for (int p = 0; p < 16; p++) {
			if ((err = dll_phase(m, p)) != 0)
				return err;
			ok[p] = tuning_ok(m);
			n += ok[p];
		}
		/* all 16 passing hides where the edge is: measure again */
		if (n > 0 && n < 16)
			break;
	}
	if (n == 0)
		return EIO;
	m->phase = pick_phase(ok);
	if (m->phase < 0)
		return EIO;
	if ((err = dll_phase(m, m->phase)) != 0)
		return err;
	m->tuned = 1;
	printf("%s: tuning: phases ", m->s->name);
	for (int p = 0; p < 16; p++)
		printf("%c", ok[p] ? '+' : '.');
	printf(", using %d\n", m->phase);
	return 0;
}

/* ---- modes ---- */

/* Back to the firmware's mode: HS, 8-bit SDR, 50 MHz. */
static int
to_hs(struct msm *m)
{
	int err;

	select_default(m);
	set_clock(m, 50000000, 1);
	set_uhs(m, T_HS);
	m->tuned = 0;
	if ((err = card_switch(m, EXT_HS_TIMING, TIMING_HS)) != 0 ||
	    (err = card_switch(m, EXT_BUS_WIDTH, BUS_8)) != 0)
		return err;
	return card_status(m);
}

static int
try_ddr52(struct msm *m)
{
	int err;

	if ((err = card_switch(m, EXT_BUS_WIDTH, BUS_8_DDR)) != 0)
		return err;
	select_default(m);
	set_clock(m, 52000000, 2);	/* 100 MHz core, 50 MHz card */
	set_uhs(m, T_DDR52);
	return card_status(m);
}

/* HS200; for_hs400: tune the way HS400 needs (core x2, MCLK/2). */
static int
try_hs200(struct msm *m, int for_hs400)
{
	int err;

	if ((err = card_switch(m, EXT_HS_TIMING, TIMING_HS200)) != 0)
		return err;
	/* HS200 timing at HS clock first: status before full speed */
	set_uhs(m, T_HS200);
	if ((err = card_status(m)) != 0)
		return err;
	if (for_hs400) {
		select_hs400(m);
		set_clock(m, 200000000, 2);
	} else {
		select_default(m);
		set_clock(m, 200000000, 1);
	}
	set_uhs(m, T_HS200);
	if ((err = tune(m)) != 0)
		return err;
	return card_status(m);
}

static int
try_hs400(struct msm *m)
{
	int err;

	if ((err = try_hs200(m, 1)) != 0)
		return err;
	/* HS at HS clock, then 8-bit DDR, then HS400 */
	if ((err = card_switch(m, EXT_HS_TIMING, TIMING_HS)) != 0)
		return err;
	select_default(m);
	set_clock(m, 52000000, 1);
	set_uhs(m, T_HS);
	if ((err = card_status(m)) != 0 ||
	    (err = card_switch(m, EXT_BUS_WIDTH, BUS_8_DDR)) != 0 ||
	    (err = card_switch(m, EXT_HS_TIMING, TIMING_HS400)) != 0)
		return err;
	select_hs400(m);
	set_clock(m, 200000000, 2);
	set_uhs(m, T_HS400);
	if ((err = hs400_calibrate(m)) != 0)
		return err;
	return card_status(m);
}

/* EXT_CSD at the new speed must match the one read at boot. */
static int
verify(struct msm *m, const uint8_t *ext0)
{
	int nd = 0;

	if (sdhc_read_block(m->s, MMC_SEND_EXT_CSD, 0, m->buf, 512))
		return EIO;
	for (int i = 0; i < 512; i++)
		if (i != EXT_BUS_WIDTH && i != EXT_HS_TIMING &&
		    m->buf[i] != ext0[i])
			nd++;
	return nd ? EIO : 0;
}

void
sdhc_msm_bus_speed(struct sdhc *s, const uint8_t *ext)
{
	static struct msm msm;
	struct msm *m = &msm;
	static const char *const names[] = { "", "DDR52", "HS200", "HS400" };
	uint32_t ver;
	int mode, err;

	memset(m, 0, sizeof(*m));
	m->s = s;
	m->phase = -1;
	if (s->sdcc == 0)
		return;
	if (ext[EXT_HS_TIMING] != TIMING_HS || ext[EXT_BUS_WIDTH] != BUS_8) {
		printf("%s: bus not in HS 8-bit SDR (timing %u width %u): "
		    "left as it is\n", s->name, ext[EXT_HS_TIMING],
		    ext[EXT_BUS_WIDTH]);
		return;
	}
	ver = r4(m, MSM_MCI_VERSION);
	if ((ver >> 28) == 1) {
		m->lpp14 = (ver & 0xff) >= 0x42;
		m->tassadar = (ver & 0xff) >= 0x71;
	}
	m->dll_cfg = OF_getpropint(s->fdt_node, "qcom,dll-config", 0);
	m->ddr_cfg = OF_getpropint(s->fdt_node, "qcom,ddr-config",
	    0x80040873);
	find_rca(m);

	for (mode = s->opt_speed; mode >= SPEED_DDR52; mode--) {
		uint8_t ct = ext[EXT_CARD_TYPE];
		if ((mode == SPEED_HS400 && !(ct & CT_HS400_18)) ||
		    (mode == SPEED_HS200 && !(ct & CT_HS200_18)) ||
		    (mode == SPEED_DDR52 && !(ct & CT_DDR52)))
			continue;
		if (mode == SPEED_HS400 && ((ver >> 28) != 1 ||
		    (ver & 0xff) < 0x49))
			continue;	/* DDR_CONFIG elsewhere: not here */
		if ((err = signal_180(m)) != 0) {
			printf("%s: 1.8 V signalling did not stick\n",
			    s->name);
			break;
		}
		err = mode == SPEED_HS400 ? try_hs400(m) :
		    mode == SPEED_HS200 ? try_hs200(m, 0) : try_ddr52(m);
		if (err == 0)
			err = verify(m, ext);
		if (err == 0) {
			printf("%s: bus %s, card clock %u Hz (core %u Hz), "
			    "rca %u, sdcc v%#x\n", s->name, names[mode],
			    mode == SPEED_HS200 ? m->gcc_hz : m->gcc_hz / 2,
			    m->gcc_hz, m->rca, ver);
			return;
		}
		printf("%s: %s failed (%d), back to HS\n", s->name,
		    names[mode], err);
		if ((err = to_hs(m)) != 0 || (err = verify(m, ext)) != 0) {
			printf("%s: cannot get back to HS (%d)\n", s->name,
			    err);
			return;
		}
	}
	printf("%s: bus HS, card clock %u Hz\n", s->name, m->gcc_hz ?
	    m->gcc_hz : qcgcc_sdcc_cur(s->sdcc) / 8);
}
