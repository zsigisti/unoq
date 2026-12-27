/*
 * Synopsys DesignWare USB3 (DWC3) in device mode, SuperSpeed when the
 * QMP USB3 PHY comes up (high speed otherwise), presenting a CDC-ACM
 * serial function and a CDC-NCM network link.  The host sees /dev/ttyACM*
 * (Linux), cu.usbmodem* (macOS) or a COM port (Windows); the board's
 * console terminal is mirrored onto it.
 *
 * Board glue for the Qualcomm QCM2290 (UNO Q): GCC clocks, the SMMU
 * stream bypass, the QUSB2 PHY and the qscratch VBUS override.
 * Register semantics follow the DWC3 databook as used by Linux's
 * drivers/usb/dwc3 (core.h, ep0.c, gadget.c).
 */
#include <sys/systm.h>
#include <sys/malloc.h>
#include <sys/device.h>
#include <sys/lock.h>
#include <sys/mbuf.h>
#include <machine/cpufunc.h>
#include <machine/pmap.h>
#include <machine/intr.h>
#include <dev/ofw/fdt.h>
#include <dev/ofw/openfirm.h>
#include <dev/qcom/qcom.h>
#include <dev/uart/uart.h>
#include <uvm/uvm_page.h>

/* ---- registers ---- */
#define GCTL		0xc110
#define  GCTL_PRTCAPDIR(n)	((n) << 12)
#define  GCTL_PRTCAP_MASK	(3U << 12)
#define  GCTL_CORESOFTRESET	(1U << 11)
#define  GCTL_SCALEDOWN_MASK	(3U << 4)
#define  GCTL_DSBLCLKGTNG	(1U << 0)
#define GUCTL1		0xc11c
#define  GUCTL1_PARKMODE_DISABLE_SS (1U << 17)
#define GSNPSID		0xc120
#define GHWPARAMS0	0xc140
#define GHWPARAMS7	0xc15c
#define GUSB2PHYCFG	0xc200
#define  U2_PHYSOFTRST		(1U << 31)
#define  U2_ENBLSLPM		(1U << 8)
#define  U2_SUSPHY		(1U << 6)
#define GUSB3PIPECTL	0xc2c0
#define  U3_PHYSOFTRST		(1U << 31)
#define  U3_UX_EXIT_PX		(1U << 27)
#define  U3_SUSPHY		(1U << 17)
#define GEVNTADRLO	0xc400
#define GEVNTADRHI	0xc404
#define GEVNTSIZ	0xc408
#define  GEVNTSIZ_INTMASK	(1U << 31)
#define GEVNTCOUNT	0xc40c
#define DCFG		0xc700
#define  DCFG_DEVADDR_MASK	(0x7fU << 3)
#define  DCFG_DEVADDR(a)	((uint32_t)(a) << 3)
#define  DCFG_SPEED_MASK	7U
#define  DCFG_HIGHSPEED		0U
#define  DCFG_SUPERSPEED	4U
#define  DCFG_NUMP_MASK		(0x1fU << 17)
#define  DCFG_NUMP(n)		((uint32_t)(n) << 17)
#define  DCFG_LPM_CAP		(1U << 22)
#define DCTL		0xc704
#define  DCTL_RUN_STOP		(1U << 31)
#define  DCTL_CSFTRST		(1U << 30)
#define DEVTEN		0xc708
#define DSTS		0xc70c
#define  DSTS_DEVCTRLHLT	(1U << 22)
#define  DSTS_CONNECTSPD	7U
#define  DSTS_LINKST(v)	(((v) >> 18) & 0xf)
#define  LINKST_SUSPEND	3U		/* no traffic from the host, not even SOFs */
#define  DSTS_SUPERSPEED	4U
#define DALEPENA	0xc720
#define DEPCMDPAR2(n)	(0xc800 + (n) * 0x10)
#define DEPCMDPAR1(n)	(0xc804 + (n) * 0x10)
#define DEPCMDPAR0(n)	(0xc808 + (n) * 0x10)
#define DEPCMD(n)	(0xc80c + (n) * 0x10)
#define  CMD_SETEPCONFIG	1
#define  CMD_SETTRANSFRESOURCE	2
#define  CMD_SETSTALL		4
#define  CMD_CLEARSTALL		5
#define  CMD_STARTTRANSFER	6
#define  CMD_UPDATETRANSFER	7
#define  CMD_ENDTRANSFER	8
#define  CMD_DEPSTARTCFG	9
#define  CMD_CMDACT		(1U << 10)
#define  CMD_CMDIOC		(1U << 8)
#define  CMD_FORCERM		(1U << 11)
#define  CMD_PARAM(x)		((uint32_t)(x) << 16)
#define  CMD_STATUS(x)		(((x) >> 12) & 0xf)
#define  CMD_RSC_IDX(x)		(((x) >> 16) & 0x7f)

#define DEPCFG_EP_TYPE(n)	((uint32_t)(n) << 1)
#define DEPCFG_MPS(n)		((uint32_t)(n) << 3)
#define DEPCFG_FIFO(n)		((uint32_t)(n) << 17)
#define DEPCFG_BURST(n)		((uint32_t)(n) << 22)	/* bursts - 1 */
#define DEPCFG_ACTION_MODIFY	(2U << 30)
#define DEPCFG_XFER_COMPLETE_EN	(1U << 8)
#define DEPCFG_XFER_IN_PROGRESS_EN (1U << 9)
#define DEPCFG_XFER_NOT_READY_EN (1U << 10)
#define DEPCFG_EP_NUMBER(n)	((uint32_t)(n) << 25)
#define EPTYPE_CONTROL	0
#define EPTYPE_BULK	2
#define EPTYPE_INTR	3

/* qscratch (Qualcomm glue) */
#define QS_GENERAL_CFG		0x08
#define  PIPE_UTMI_CLK_SEL	(1U << 0)
#define  PIPE3_PHYSTATUS_SW	(1U << 3)
#define  PIPE_UTMI_CLK_DIS	(1U << 8)
#define QS_HS_PHY_CTRL		0x10
#define  UTMI_OTG_VBUS_VALID	(1U << 20)
#define  SW_SESSVLD_SEL		(1U << 28)
#define QS_SS_PHY_CTRL		0x30
#define  LANE0_PWR_PRESENT	(1U << 24)

/* TRB */
struct trb {
	uint32_t	bpl, bph, size, ctrl;
};
#define TRB_HWO		(1U << 0)
#define TRB_LST		(1U << 1)
#define TRB_CSP		(1U << 3)	/* OUT: go on after a short packet */
#define TRB_ISP_IMI	(1U << 10)
#define TRB_IOC		(1U << 11)
#define TRBCTL(n)	((uint32_t)(n) << 4)
#define TRBCTL_NORMAL	TRBCTL(1)
#define TRBCTL_SETUP	TRBCTL(2)
#define TRBCTL_STATUS2	TRBCTL(3)
#define TRBCTL_STATUS3	TRBCTL(4)
#define TRBCTL_DATA	TRBCTL(5)
#define TRBCTL_LINK	TRBCTL(8)

/* events */
#define EVT_DEV_DISCONNECT	0
#define EVT_DEV_RESET		1
#define EVT_DEV_CONNECT_DONE	2
#define DEPEVT_XFERCOMPLETE	1
#define DEPEVT_XFERINPROGRESS	2
#define DEPEVT_XFERNOTREADY	3
#define DEPEVT_CMDCMPLT		7
#define EVTBUF_SIZE		4096

/* physical endpoints */
#define EP0OUT		0
#define EP0IN		1
#define EP_DATA_OUT	2	/* ep1 OUT */
#define EP_DATA_IN	3	/* ep1 IN */
#define EP_NOTIFY_IN	5	/* ep2 IN */
#define EP_NET_NOTIFY	7	/* ep3 IN: CDC-NCM notifications */
#define EP_NET_OUT	8	/* ep4 OUT: frames from the host */
#define EP_NET_IN	9	/* ep4 IN: frames to the host */
#define NET_IFACE_COMM	2
#define NET_IFACE_DATA	3
#define HS_BULK_MPS	512
#define SS_BULK_MPS	1024
#define SS_BURST	16	/* packets per burst (bMaxBurst + 1) */
/*
 * NCM transfer block sizes.  To the host: 16 KiB, several full frames per
 * transfer.  From the host: 8 KiB of at most 5 frames.  Linux's cdc_ncm
 * pads a full block to dwNtbOutMaxSize, so 4 KiB carried only two
 * 1514-byte frames per 4096 bus bytes; 8 KiB carries five.  It also
 * holds outgoing frames until wNtbOutMaxDatagrams of them (default 40)
 * or its timer: in a board->host stream those are the ACKs, and the
 * bigger block alone cost that direction 2-3 MiB/s.  The cap of 5 sends
 * them on sooner.  Measured on the board 2026-12-11 (100 MiB nc, MiB/s
 * host->board / board->host): 4 KiB 26.5 / 37-39, 8 KiB 32.2 / 35.5-36,
 * 8 KiB + cap 5 32.3-33.6 / 37-39.5, 16 KiB + cap 10 30.6-31 / 37.6-39.
 * Sizes that are not a multiple of 512 were slower (7764: 29.5): each
 * block then ends in a short packet.
 */
#define NTB_MAX		16384	/* to the host (dwNtbInMaxSize) */
#define NTB_OUT_MAX	8192	/* from the host (dwNtbOutMaxSize) */
#define NTB_OUT_DGRAMS	5	/* frames per block from the host */
/*
 * The network endpoints run TRB rings (as Linux's dwc3 gadget does): the
 * controller always has buffers queued and moves straight on to the next
 * one while we refill the finished ones, instead of idling between one
 * transfer and the next.  OUT: RXRING blocks of NTB_OUT_MAX; IN: NTXBUF
 * blocks of NTB_MAX, each one TRB plus maybe a zero-length one.
 */
#define RXRING		16
#define TXRING		16	/* TRB slots */
#define NTXBUF		4
#define RXBUF_ORDER	5	/* RXRING * NTB_OUT_MAX = 2^5 pages */
#define TXBUF_ORDER	4	/* NTXBUF * NTB_MAX = 2^4 pages */
#define MS_VENDOR_CODE	0x5a	/* bRequest for the Microsoft OS descriptor */

/* ---- USB protocol ---- */
struct usb_setup {
	uint8_t		bmRequestType, bRequest;
	uint16_t	wValue, wIndex, wLength;
} __packed;

#define UT_READ		0x80
#define UR_GET_STATUS		0
#define UR_CLEAR_FEATURE	1
#define UR_SET_FEATURE		3
#define UR_SET_ADDRESS		5
#define UR_GET_DESCRIPTOR	6
#define UR_GET_CONFIG		8
#define UR_SET_CONFIG		9
#define UR_GET_INTERFACE	10
#define UR_SET_INTERFACE	11
#define CDC_SET_LINE_CODING	0x20
#define CDC_GET_LINE_CODING	0x21
#define CDC_SET_CONTROL_LINE_STATE 0x22
#define CDC_SEND_BREAK		0x23

static const uint8_t dev_desc[18] = {
	18, 1, 0x00, 0x02,		/* USB 2.0 */
	0xef, 0x02, 0x01,		/* misc / IAD */
	64,
	0x09, 0x12, 0x01, 0x00,		/* pid.codes test VID 0x1209 PID 0x0001 */
	0x01, 0x01,			/* bcdDevice 1.01 (NCM; hosts re-read) */
	1, 2, 3, 1
};

static const uint8_t qual_desc[10] = {
	10, 6, 0x00, 0x02, 0xef, 0x02, 0x01, 64, 1, 0
};

#define CFG_LEN	160
static const uint8_t cfg_desc[CFG_LEN] = {
	9, 2, CFG_LEN, 0, 4, 1, 0, 0x80, 250,	/* config: 4 ifaces, 500 mA */
	8, 11, 0, 2, 2, 2, 1, 0,		/* IAD: ifaces 0-1, CDC ACM */
	9, 4, 0, 0, 1, 2, 2, 1, 0,		/* iface 0: comm, 1 ep */
	5, 0x24, 0x00, 0x10, 0x01,		/* CDC header 1.10 */
	5, 0x24, 0x01, 0x00, 1,			/* call management */
	4, 0x24, 0x02, 0x02,			/* ACM: line coding+state */
	5, 0x24, 0x06, 0, 1,			/* union: master 0, slave 1 */
	7, 5, 0x82, 3, 16, 0, 9,		/* ep2 IN interrupt */
	9, 4, 1, 0, 2, 0x0a, 0, 0, 0,		/* iface 1: data, 2 eps */
	7, 5, 0x01, 2, 0x00, 0x02, 0,		/* ep1 OUT bulk 512 */
	7, 5, 0x81, 2, 0x00, 0x02, 0,		/* ep1 IN bulk 512 */
	/*
	 * CDC-NCM: USB Ethernet to the host (net/if_ecm.c side: dwc3 below).
	 * NCM rather than ECM because Windows 10/11 ship a driver for it
	 * (UsbNcm); Linux, macOS and OpenWrt (cdc_ncm) have one too.
	 */
	8, 11, 2, 2, 2, 0x0d, 0, 0,		/* IAD: ifaces 2-3, CDC NCM */
	9, 4, 2, 0, 1, 2, 0x0d, 0, 0,		/* iface 2: comm, 1 ep */
	5, 0x24, 0x00, 0x10, 0x01,		/* CDC header 1.10 */
	5, 0x24, 0x06, 2, 3,			/* union: master 2, slave 3 */
	13, 0x24, 0x0f, 4, 0, 0, 0, 0,		/* ethernet: MAC = string 4 */
	    0xea, 0x05, 0, 0, 0,		/*   max segment 1514 */
	6, 0x24, 0x1a, 0x00, 0x01, 0x01,	/* NCM 1.0: packet filter req */
	7, 5, 0x83, 3, 16, 0, 9,		/* ep3 IN interrupt */
	9, 4, 3, 0, 0, 0x0a, 0, 1, 0,		/* iface 3 alt 0: no traffic */
	9, 4, 3, 1, 2, 0x0a, 0, 1, 0,		/* iface 3 alt 1: 2 eps, NTB */
	7, 5, 0x04, 2, 0x00, 0x02, 0,		/* ep4 OUT bulk 512 */
	7, 5, 0x84, 2, 0x00, 0x02, 0,		/* ep4 IN bulk 512 */
};
_Static_assert(sizeof(cfg_desc) == CFG_LEN, "config descriptor length");

/*
 * The SuperSpeed configuration is the same one with 1024-byte bulk
 * endpoints, each endpoint followed by its companion descriptor (bursts
 * of SS_BURST packets on bulk); built once by ss_cfg_build().
 */
#define CFG_NEPS	6
static uint8_t	ss_cfg_desc[CFG_LEN + 6 * CFG_NEPS];
static size_t	ss_cfg_len;

static void
ss_cfg_build(void)
{
	size_t i = 0, o = 0;
	int neps = 0;

	while (i < CFG_LEN) {
		uint8_t len = cfg_desc[i], type = cfg_desc[i + 1];
		memcpy(ss_cfg_desc + o, cfg_desc + i, len);
		if (type == 5) {
			uint8_t *ep = ss_cfg_desc + o, *c = ep + len;
			int bulk = (ep[3] & 3) == 2;
			if (bulk) {
				ep[4] = SS_BULK_MPS & 0xff;
				ep[5] = SS_BULK_MPS >> 8;
			}
			c[0] = 6;
			c[1] = 0x30;		/* SS endpoint companion */
			c[2] = bulk ? SS_BURST - 1 : 0;
			c[3] = 0;
			c[4] = bulk ? 0 : ep[4];	/* bytes per interval */
			c[5] = bulk ? 0 : ep[5];
			o += 6;
			neps++;
		}
		o += len;
		i += len;
	}
	if (neps != CFG_NEPS)	/* buffer sized for CFG_NEPS companions */
		printf("dwc3: SS config has %d endpoints, expected %d\n",
		    neps, CFG_NEPS);
	ss_cfg_desc[2] = o & 0xff;
	ss_cfg_desc[3] = o >> 8;
	ss_cfg_desc[8] = 500 / 8;		/* bMaxPower: 8 mA units at SS */
	ss_cfg_len = o;
}

/* BOS: USB 2.0 extension (no LPM) and SuperSpeed capability (U1/U2
 * exit latencies as Linux's dwc3 gadget reports them; we never enable
 * either low-power state) */
static const uint8_t bos_desc[22] = {
	5, 15, 22, 0, 2,			/* BOS, total 22, 2 caps */
	7, 16, 2, 0, 0, 0, 0,			/* USB 2.0 extension */
	10, 16, 3, 0,				/* SuperSpeed USB */
	0x0e, 0x00,				/*   speeds: FS, HS, SS */
	1,					/*   full functionality from FS */
	0x0a, 0xff, 0x07,			/*   U1 10 us, U2 2047 us */
};

/* string 4: the host side's MAC for the NCM link (ours is ...:02) */
static const char *const strings[] = { NULL, OSNAME, "UNO Q console",
    "0001", "020000554E01" };

/* NCM transfer block limits: NTB16 only, NTB_MAX in, NTB_OUT_MAX out,
 * datagrams 4-byte aligned, at most NTB_OUT_DGRAMS per block from the
 * host (none for ours) */
static const uint8_t ntb_params[28] = {
	28, 0, 0x01, 0x00,			/* length, formats: NTB16 */
	NTB_MAX & 0xff, NTB_MAX >> 8, 0, 0,	/* dwNtbInMaxSize */
	4, 0, 0, 0, 4, 0, 0, 0,			/* in divisor, rem, align */
	NTB_OUT_MAX & 0xff, NTB_OUT_MAX >> 8, 0, 0, /* dwNtbOutMaxSize */
	4, 0, 0, 0, 4, 0, NTB_OUT_DGRAMS, 0,	/* out divisor, rem, align, max */
};

/* Microsoft OS 1.0 descriptors */
static const uint8_t ms_os_string[18] = {
	18, 3, 'M', 0, 'S', 0, 'F', 0, 'T', 0, '1', 0, '0', 0, '0', 0,
	MS_VENDOR_CODE, 0
};
static const uint8_t ms_compat_id[40] = {
	40, 0, 0, 0, 0x00, 0x01, 0x04, 0x00,	/* length, version 1.0, index 4 */
	1, 0, 0, 0, 0, 0, 0, 0,			/* one function */
	NET_IFACE_COMM, 1,			/* first interface, reserved */
	'W', 'I', 'N', 'N', 'C', 'M', 0, 0,	/* compatible ID */
	0, 0, 0, 0, 0, 0, 0, 0,			/* sub-compatible ID */
	0, 0, 0, 0, 0, 0
};

/* ---- state ---- */
enum ep0state { EP0_SETUP, EP0_DATA, EP0_STATUS };

struct dwc3 {
	vaddr_t		 base, qs;
	int		 irq;
	struct spinlock	 lock;
	int		 ss_phy;	/* QMP PHY up: SuperSpeed allowed */
	int		 ss;		/* connected at SuperSpeed */
	uint32_t	 bulk_mps;	/* 512 or 1024 */
	uint32_t	 ep0_mps;	/* 64 or 512 */
	uint64_t	 ss_since;	/* tick of an SS connect not yet configured */
	int		 ss_fallback;	/* SS never configured: HS from now on */

	/* DMA memory (physical pages, cacheable + explicit maintenance) */
	paddr_t		 evt_pa, ep0_pa, bulk_pa;
	uint8_t		*evt, *ep0;
	struct trb	*ep0_trb;
	uint8_t		*setup_buf, *ep0_buf;
	struct trb	*out_trb, *in_trb;
	uint8_t		*rx_buf, *tx_buf;
	paddr_t		 rx_pa, tx_pa;
	uint32_t	 evt_pos;

	uint8_t		 xfer_rsc[16];	/* transfer resource per physical ep */
	uint8_t		 xfer_active[16]; /* a started transfer not completed */
	enum ep0state	 ep0state;
	int		 ep0_dir_in;	/* data stage direction */
	int		 ep0_three;	/* has a data stage */
	int		 ep0_pending_status;
	struct usb_setup setup;
	uint8_t		 pending_addr;
	int		 line_coding_out;

	int		 configured;
	int		 dtr;
	int		 rx_busy, tx_busy;
	uint32_t	 rx_off, rx_len;	/* received, not yet taken by the tty */
	uint32_t	 rx_req, tx_req;
	uint8_t		 line_coding[7];

	/* console TX ring */
	char		 txq[16384];
	unsigned	 txq_head, txq_tail;

	/* CDC-NCM */
	int		 net_alt;	/* data interface alt setting */
	uint32_t	 ntb_in_max;	/* host's NTB input size, <= NTB_MAX */
	uint16_t	 ntb_seq;	/* NTH16 sequence of our NTBs */
	int		 ntb_in_size_out; /* SET_NTB_INPUT_SIZE data pending */
	int		 net_ntf_next;	/* notification after the current one */
	struct trb	*net_ntf_trb;
	uint8_t		*net_rx, *net_tx, *net_ntf;
	struct trb	*rx_ring, *tx_ring;	/* RXRING/TXRING + a link TRB */
	unsigned	 rx_next;		/* next RX TRB to complete */
	int		 rx_started, tx_started;
	unsigned	 tx_head, tx_tail, tx_inflight;	/* TRB slots */
	int8_t		 tx_slot_buf[TXRING];	/* buffer freed with the slot */
	unsigned	 tx_buf_busy;		/* bitmask of NTXBUF */
#define NET_TXQ		128
	struct mbuf	*net_txq[NET_TXQ];	/* one frame each */
	unsigned	 net_txq_head, net_txq_tail;
};

static struct dwc3 *sc0;

static inline uint16_t le16dec(const uint8_t *p) { return p[0] | p[1] << 8; }
static inline uint32_t le32dec(const uint8_t *p)
{
	return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
}
static inline void le16enc(uint8_t *p, uint16_t v) { p[0] = v; p[1] = v >> 8; }
static inline void le32enc(uint8_t *p, uint32_t v)
{
	p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24;
}
static int	usbdebug;	/* "usbdebug" on the command line */

/* ncmdebug: cheap counters, dumped once a second while traffic flows */
static uint64_t	p_rxbytes, p_txbytes;	/* payload bytes (NCM blocks) */
static uint64_t	p_rxframes, p_txframes;	/* Ethernet frames */
static uint64_t	p_rxtrb, p_txtrb;		/* completed TRBs */
static uint64_t	p_depcmd, p_depcmdpoll;
static uint64_t	p_rxdone, p_rxntb, p_evtout, p_evtin;
static unsigned	p_rxmaxrun, p_txq_hwm;
static uint64_t	p_rxgap_max;		/* max ticks between rx drains */
static uint64_t	p_last_rx_tick;

static inline uint32_t rd(struct dwc3 *sc, uint32_t r) { return mmio_read32(sc->base + r); }
static inline void wr(struct dwc3 *sc, uint32_t r, uint32_t v) { mmio_write32(sc->base + r, v); }

static paddr_t
va2pa(void *p)
{
	paddr_t pa;

	if ((vaddr_t)p >= DEVMAP_BASE && (vaddr_t)p < DEVMAP_BASE + DEVMAP_SIZE &&
	    pmap_kextract((vaddr_t)p, &pa))
		return pa;	/* the uncached ring page */
	return DMAP_TO_PHYS((vaddr_t)p);
}

static int
depcmd(struct dwc3 *sc, int ep, uint32_t cmd, uint32_t p0, uint32_t p1,
    uint32_t p2)
{
	uint32_t v;

	p_depcmd++;
	wr(sc, DEPCMDPAR0(ep), p0);
	wr(sc, DEPCMDPAR1(ep), p1);
	wr(sc, DEPCMDPAR2(ep), p2);
	wr(sc, DEPCMD(ep), cmd | CMD_CMDACT);
	for (int i = 0; i < 100000; i++) {
		v = rd(sc, DEPCMD(ep));
		p_depcmdpoll++;
		if (!(v & CMD_CMDACT)) {
			if (CMD_STATUS(v))
				return -(int)CMD_STATUS(v);
			return (int)v;
		}
		delay(1);
	}
	return -100;
}

static void
ep_config(struct dwc3 *sc, int ep, int type, int mps, int modify)
{
	uint32_t p0 = DEPCFG_EP_TYPE(type) | DEPCFG_MPS(mps);

	if (sc->ss && type == EPTYPE_BULK)
		p0 |= DEPCFG_BURST(SS_BURST - 1);
	uint32_t p1 = DEPCFG_XFER_COMPLETE_EN | DEPCFG_EP_NUMBER(ep);

	if (ep & 1)
		p0 |= DEPCFG_FIFO(ep >> 1);
	if (modify)
		p0 |= DEPCFG_ACTION_MODIFY;
	if (type == EPTYPE_CONTROL)
		p1 |= DEPCFG_XFER_NOT_READY_EN;
	if (type == EPTYPE_INTR)
		p1 |= 3U << 16;		/* bInterval - 1 (approximate) */
	if (ep == EP_NET_OUT || ep == EP_NET_IN)
		p1 |= DEPCFG_XFER_IN_PROGRESS_EN;	/* ring TRBs */
	depcmd(sc, ep, CMD_SETEPCONFIG, p0, p1, 0);
	if (!modify)
		depcmd(sc, ep, CMD_SETTRANSFRESOURCE, 1, 0, 0);
}

static void
trb_start(struct dwc3 *sc, int ep, struct trb *t, paddr_t buf, uint32_t len,
    uint32_t type)
{
	t->bpl = (uint32_t)buf;
	t->bph = (uint32_t)(buf >> 32);
	t->size = len;
	t->ctrl = type | TRB_HWO | TRB_LST | TRB_IOC |
	    (!(ep & 1) ? TRB_ISP_IMI : 0);
	dcache_wb_poc((vaddr_t)t, sizeof(*t));
	paddr_t tp = va2pa(t);
	int r = depcmd(sc, ep, CMD_STARTTRANSFER, (uint32_t)(tp >> 32),
	    (uint32_t)tp, 0);
	if (r < 0) {
		printf("dwc3: ep%d start transfer failed (%d)\n", ep, r);
		return;
	}
	sc->xfer_rsc[ep] = CMD_RSC_IDX((uint32_t)r);
	sc->xfer_active[ep] = 1;
}

/* end a transfer still in flight; the controller wants its resource */
static void
ep_end(struct dwc3 *sc, int ep)
{
	if (!sc->xfer_active[ep])
		return;
	depcmd(sc, ep, CMD_ENDTRANSFER | CMD_FORCERM |
	    CMD_PARAM(sc->xfer_rsc[ep]), 0, 0, 0);
	sc->xfer_active[ep] = 0;
}

/*
 * A bus reset or disconnect in the middle of a control transfer (Windows
 * resets right after its first 64-byte device-descriptor read, QEMU's
 * passthrough resets several times) leaves ep0's data or status transfer
 * pending and no setup buffer armed: the next SETUP is never answered.
 * End what is in flight and wait for a new SETUP.
 */
static void ep0_setup_stage(struct dwc3 *);
static void
ep0_restart(struct dwc3 *sc)
{
	if (sc->ep0state == EP0_SETUP && sc->xfer_active[EP0OUT])
		return;
	ep_end(sc, EP0OUT);
	ep_end(sc, EP0IN);
	ep0_setup_stage(sc);
}

/* ---- control endpoint ---- */

static void
ep0_setup_stage(struct dwc3 *sc)
{
	sc->ep0state = EP0_SETUP;
	sc->ep0_pending_status = 0;
	dcache_wbinv_poc((vaddr_t)sc->setup_buf, 64);
	trb_start(sc, EP0OUT, sc->ep0_trb, va2pa(sc->setup_buf), 8,
	    TRBCTL_SETUP);
}

static void
ep0_stall(struct dwc3 *sc)
{
	struct usb_setup *s = &sc->setup;

	/* rare and always worth knowing: which request we refused */
	printf("dwc3: stall %02x %02x %04x %04x %04x (state %d)\n",
	    s->bmRequestType, s->bRequest, s->wValue, s->wIndex, s->wLength,
	    sc->ep0state);
	depcmd(sc, EP0OUT, CMD_SETSTALL, 0, 0, 0);
	ep0_setup_stage(sc);
}

static void
ep0_data_in(struct dwc3 *sc, const void *data, size_t len)
{
	if (len > sc->setup.wLength)
		len = sc->setup.wLength;
	memcpy(sc->ep0_buf, data, len);
	dcache_wb_poc((vaddr_t)sc->ep0_buf, len ? len : 1);
	sc->ep0state = EP0_DATA;
	sc->ep0_dir_in = 1;
	trb_start(sc, EP0IN, sc->ep0_trb, va2pa(sc->ep0_buf), len,
	    TRBCTL_DATA);
}

static void
ep0_data_out(struct dwc3 *sc)
{
	sc->ep0state = EP0_DATA;
	sc->ep0_dir_in = 0;
	/* an OUT request must be a whole number of packets */
	dcache_wbinv_poc((vaddr_t)sc->ep0_buf, sc->ep0_mps);
	trb_start(sc, EP0OUT, sc->ep0_trb, va2pa(sc->ep0_buf), sc->ep0_mps,
	    TRBCTL_DATA);
}

static void
ep0_status(struct dwc3 *sc)
{
	/* status goes opposite to the data stage (IN if none) */
	int ep = (sc->ep0_three && sc->ep0_dir_in) ? EP0OUT : EP0IN;

	sc->ep0state = EP0_STATUS;
	trb_start(sc, ep, sc->ep0_trb, va2pa(sc->ep0_buf), 0,
	    sc->ep0_three ? TRBCTL_STATUS3 : TRBCTL_STATUS2);
}

static void acm_start_rx(struct dwc3 *);
static void net_ring_reset(struct dwc3 *);
static void net_rx_ntb(const uint8_t *, uint32_t);
static void net_set_alt(struct dwc3 *, int);
static void net_start_rx(struct dwc3 *);
static void net_kick_tx(struct dwc3 *);
static void acm_kick_tx(struct dwc3 *);

static void
set_config(struct dwc3 *sc, int cfg)
{
	if (cfg == 0) {
		sc->configured = 0;
		return;
	}
	depcmd(sc, EP0OUT, CMD_DEPSTARTCFG | CMD_PARAM(2), 0, 0, 0);
	ep_config(sc, EP_DATA_OUT, EPTYPE_BULK, sc->bulk_mps, 0);
	ep_config(sc, EP_DATA_IN, EPTYPE_BULK, sc->bulk_mps, 0);
	ep_config(sc, EP_NOTIFY_IN, EPTYPE_INTR, 16, 0);
	ep_config(sc, EP_NET_NOTIFY, EPTYPE_INTR, 16, 0);
	ep_config(sc, EP_NET_OUT, EPTYPE_BULK, sc->bulk_mps, 0);
	ep_config(sc, EP_NET_IN, EPTYPE_BULK, sc->bulk_mps, 0);
	wr(sc, DALEPENA, rd(sc, DALEPENA) | (1U << EP_DATA_OUT) |
	    (1U << EP_DATA_IN) | (1U << EP_NOTIFY_IN) | (1U << EP_NET_NOTIFY) |
	    (1U << EP_NET_OUT) | (1U << EP_NET_IN));
	sc->net_alt = 0;
	net_ring_reset(sc);
	sc->ntb_in_max = NTB_MAX;
	sc->configured = 1;
	sc->ss_since = 0;
	printf("dwc3: configured at %s speed\n", sc->ss ? "super" : "high");
	sc->rx_busy = sc->tx_busy = 0;
	sc->rx_off = sc->rx_len = 0;
	acm_start_rx(sc);
}

static size_t
string_desc(int idx, uint8_t *buf)
{
	if (idx == 0) {
		buf[0] = 4;
		buf[1] = 3;
		buf[2] = 0x09;
		buf[3] = 0x04;
		return 4;
	}
	if (idx >= (int)nitems(strings))
		return 0;
	const char *s = strings[idx];
	size_t n = strlen(s);
	buf[0] = (uint8_t)(2 + 2 * n);
	buf[1] = 3;
	for (size_t i = 0; i < n; i++) {
		buf[2 + 2 * i] = (uint8_t)s[i];
		buf[3 + 2 * i] = 0;
	}
	return 2 + 2 * n;
}

static void
handle_setup(struct dwc3 *sc)
{
	struct usb_setup *s = &sc->setup;
	uint8_t buf[64];
	int type;

	dcache_inv_poc((vaddr_t)sc->setup_buf, 8);
	memcpy(s, sc->setup_buf, sizeof(*s));
	type = s->bmRequestType & 0x60;	/* of this request, not the last */
	sc->ep0_three = s->wLength != 0;
	{
		static int nsetup;
		if (usbdebug && nsetup++ < 16)
			printf("dwc3: setup %02x %02x %04x %04x %04x\n",
			    s->bmRequestType, s->bRequest, s->wValue, s->wIndex,
			    s->wLength);
	}
	sc->line_coding_out = 0;

	sc->ntb_in_size_out = 0;

	if (type == 0x20 && (s->bmRequestType & 0x1f) == 1 &&
	    (s->wIndex & 0xff) == NET_IFACE_COMM) {	/* class (CDC NCM) */
		switch (s->bRequest) {
		case 0x43:	/* SET_ETHERNET_PACKET_FILTER: we take all */
			sc->ep0_pending_status = 1;
			return;
		case 0x80:	/* GET_NTB_PARAMETERS */
			ep0_data_in(sc, ntb_params, sizeof(ntb_params));
			return;
		case 0x83:	/* GET_NTB_FORMAT: always NTB16 */
			buf[0] = buf[1] = 0;
			ep0_data_in(sc, buf, 2);
			return;
		case 0x84:	/* SET_NTB_FORMAT: only NTB16 */
			if (s->wValue != 0)
				break;
			sc->ep0_pending_status = 1;
			return;
		case 0x85:	/* GET_NTB_INPUT_SIZE */
			le32enc(buf, sc->ntb_in_max);
			ep0_data_in(sc, buf, 4);
			return;
		case 0x86:	/* SET_NTB_INPUT_SIZE (4 or 8 bytes) */
			sc->ntb_in_size_out = 1;
			ep0_data_out(sc);
			return;
		}
		ep0_stall(sc);
		return;
	}
	/* Microsoft OS 1.0 extended compat ID: Windows loads UsbNcm for the
	 * function with compatible ID WINNCM (see string 0xee) */
	if (type == 0x40 && s->bRequest == MS_VENDOR_CODE && s->wIndex == 4 &&
	    (s->bmRequestType & 0x80)) {
		ep0_data_in(sc, ms_compat_id, sizeof(ms_compat_id));
		return;
	}
	if (type == 0x20) {		/* class (CDC ACM) */
		switch (s->bRequest) {
		case CDC_SET_LINE_CODING:
			sc->line_coding_out = 1;
			ep0_data_out(sc);
			return;
		case CDC_GET_LINE_CODING:
			ep0_data_in(sc, sc->line_coding, 7);
			return;
		case CDC_SET_CONTROL_LINE_STATE:
			sc->dtr = s->wValue & 1;
			sc->ep0_pending_status = 1;
			if (sc->dtr)
				acm_kick_tx(sc);
			return;
		case CDC_SEND_BREAK:
			sc->ep0_pending_status = 1;
			return;
		}
		ep0_stall(sc);
		return;
	}
	if (type != 0) {
		ep0_stall(sc);
		return;
	}
	switch (s->bRequest) {
	case UR_GET_DESCRIPTOR: {
		int dt = s->wValue >> 8, idx = s->wValue & 0xff;
		size_t n;
		switch (dt) {
		case 1:
			memcpy(buf, dev_desc, sizeof(dev_desc));
			if (sc->ss) {
				buf[2] = 0x20;	/* USB 3.2 */
				buf[3] = 0x03;
				buf[7] = 9;	/* ep0: 2^9 bytes */
			}
			ep0_data_in(sc, buf, sizeof(dev_desc));
			return;
		case 2:
			if (sc->ss)
				ep0_data_in(sc, ss_cfg_desc, ss_cfg_len);
			else
				ep0_data_in(sc, cfg_desc, sizeof(cfg_desc));
			return;
		case 15:
			if (!sc->ss)
				break;
			ep0_data_in(sc, bos_desc, sizeof(bos_desc));
			return;
		case 3:
			if (idx == 0xee) {	/* Microsoft OS string */
				ep0_data_in(sc, ms_os_string,
				    sizeof(ms_os_string));
				return;
			}
			if ((n = string_desc(idx, buf)) == 0)
				break;
			ep0_data_in(sc, buf, n);
			return;
		case 6:
			if (sc->ss)	/* only for high-speed capable at HS */
				break;
			ep0_data_in(sc, qual_desc, sizeof(qual_desc));
			return;
		}
		ep0_stall(sc);
		return;
	}
	case UR_SET_ADDRESS:
		wr(sc, DCFG, (rd(sc, DCFG) & ~DCFG_DEVADDR_MASK) |
		    DCFG_DEVADDR(s->wValue & 0x7f));
		sc->ep0_pending_status = 1;
		return;
	case UR_SET_CONFIG:
		set_config(sc, s->wValue & 0xff);
		sc->ep0_pending_status = 1;
		return;
	case UR_GET_CONFIG:
		buf[0] = (uint8_t)sc->configured;
		ep0_data_in(sc, buf, 1);
		return;
	case UR_GET_STATUS:
		buf[0] = buf[1] = 0;
		ep0_data_in(sc, buf, 2);
		return;
	case UR_GET_INTERFACE:
		buf[0] = (s->wIndex & 0xff) == NET_IFACE_DATA ? sc->net_alt : 0;
		ep0_data_in(sc, buf, 1);
		return;
	case UR_SET_INTERFACE:
		if ((s->wIndex & 0xff) == NET_IFACE_DATA)
			net_set_alt(sc, s->wValue & 0xff);
		sc->ep0_pending_status = 1;
		return;
	case UR_SET_FEATURE:
		/* U1/U2 enable, function suspend: accepted, never acted on
		 * (DCTL keeps both low-power states refused) */
		sc->ep0_pending_status = 1;
		return;
	case 0x30:	/* SET_SEL: exit latencies for U1/U2, unused */
		ep0_data_out(sc);
		return;
	case 0x31:	/* SET_ISOCH_DELAY */
		sc->ep0_pending_status = 1;
		return;
	case UR_CLEAR_FEATURE:
		if ((s->bmRequestType & 0x1f) == 2 && s->wValue == 0) {
			int addr = s->wIndex & 0xff;
			int ep = ((addr & 0xf) << 1) | ((addr & 0x80) ? 1 : 0);
			if (ep > 1)
				depcmd(sc, ep, CMD_CLEARSTALL, 0, 0, 0);
			/* a halt ends what was queued: start the network
			 * endpoints again */
			if ((ep == EP_NET_OUT || ep == EP_NET_IN) &&
			    sc->net_alt == 1) {
				ep_end(sc, EP_NET_OUT);
				ep_end(sc, EP_NET_IN);
				net_ring_reset(sc);
				net_start_rx(sc);
				net_kick_tx(sc);
			}
			printf("dwc3: host cleared halt on ep%d\n", ep);
		}
		sc->ep0_pending_status = 1;
		return;
	}
	ep0_stall(sc);
}

static void
ep0_event(struct dwc3 *sc, int ep, int evt, int status)
{
	if (evt == DEPEVT_XFERCOMPLETE) {
		sc->xfer_active[ep] = 0;
		switch (sc->ep0state) {
		case EP0_SETUP:
			handle_setup(sc);
			break;
		case EP0_DATA:
			if (!sc->ep0_dir_in && sc->line_coding_out) {
				dcache_inv_poc((vaddr_t)sc->ep0_buf, 64);
				memcpy(sc->line_coding, sc->ep0_buf, 7);
			}
			if (!sc->ep0_dir_in && sc->ntb_in_size_out) {
				dcache_inv_poc((vaddr_t)sc->ep0_buf, 64);
				uint32_t n = le32dec(sc->ep0_buf);
				sc->ntb_in_max = n < 2048 ? 2048 :
				    n > NTB_MAX ? NTB_MAX : n;
			}
			sc->ep0_pending_status = 1;
			break;
		case EP0_STATUS:
			ep0_setup_stage(sc);
			break;
		}
	} else if (evt == DEPEVT_XFERNOTREADY) {
		/* status bits[1:0]: 1 = data phase, 2 = status phase */
		if ((status & 3) == 2 && sc->ep0_pending_status) {
			sc->ep0_pending_status = 0;
			ep0_status(sc);
		}
	}
}

/* ---- CDC ACM data ---- */

static void
acm_start_rx(struct dwc3 *sc)
{
	if (!sc->configured || sc->rx_busy)
		return;
	sc->rx_busy = 1;
	sc->rx_req = PAGE_SIZE;
	dcache_wbinv_poc((vaddr_t)sc->rx_buf, PAGE_SIZE);
	trb_start(sc, EP_DATA_OUT, sc->out_trb, sc->rx_pa, sc->rx_req,
	    TRBCTL_NORMAL);
}

/*
 * Hand received bytes to the tty.  When its queue is full the rest stays
 * in rx_buf and the OUT endpoint is not re-armed, so the host is NAKed
 * until acm_rxwake() finds room again.  Called with sc->lock held.
 */
static void
acm_push_rx(struct dwc3 *sc)
{
	while (sc->rx_off < sc->rx_len &&
	    uart_rxchar(sc->rx_buf[sc->rx_off]) == 0)
		sc->rx_off++;
	if (sc->rx_off == sc->rx_len) {
		sc->rx_off = sc->rx_len = 0;
		sc->rx_busy = 0;
		acm_start_rx(sc);
	}
}

static void
acm_rxwake(void)
{
	struct dwc3 *sc = sc0;

	if (sc == NULL)
		return;
	spin_lock(&sc->lock);
	if (sc->rx_off < sc->rx_len)
		acm_push_rx(sc);
	spin_unlock(&sc->lock);
}

static void
acm_kick_tx(struct dwc3 *sc)
{
	uint32_t n = 0;

	if (!sc->configured || sc->tx_busy || sc->txq_head == sc->txq_tail)
		return;
	while (n < PAGE_SIZE && sc->txq_head != sc->txq_tail) {
		sc->tx_buf[n++] = sc->txq[sc->txq_head];
		sc->txq_head = (sc->txq_head + 1) % sizeof(sc->txq);
	}
	sc->tx_busy = 1;
	sc->tx_req = n;
	dcache_wb_poc((vaddr_t)sc->tx_buf, n);
	trb_start(sc, EP_DATA_IN, sc->in_trb, sc->tx_pa, n, TRBCTL_NORMAL);
}

/*
 * ---- CDC-NCM: Ethernet frames to and from the host ----
 * Frames travel in NCM transfer blocks (NTB16): a 12-byte header (NTH16),
 * one datagram pointer table (NDP16) and the frames, each 4-byte aligned.
 * We pack as many queued frames as fit into one block; the host may send
 * any number per block, and several pointer tables.
 */
#define NTH16_SIG	0x484d434e	/* "NCMH" */
#define NDP16_SIG	0x304d434e	/* "NCM0": no CRC */
#define NTH16_LEN	12

void	(*ecm_input)(const uint8_t *, size_t);	/* set by the network side;
						   called with the controller
						   lock held: copy and return */
void	(*ecm_txspace)(void);			/* a transmit slot freed;
						   interrupt context */
int	ecm_up;					/* host has the link open */
const uint8_t ecm_mac[6] = { 0x02, 0x00, 0x00, 0x55, 0x4e, 0x02 };

/* ---- TRB rings for the network endpoints ---- */

static void
ring_link(struct trb *ring, unsigned n)
{
	paddr_t pa = va2pa(ring);

	ring[n].bpl = (uint32_t)pa;
	ring[n].bph = (uint32_t)(pa >> 32);
	ring[n].size = 0;
	dmb_sy();
	ring[n].ctrl = TRBCTL_LINK | TRB_HWO;
}

/* both rings empty and stopped (after an end transfer, or not started) */
static void
net_ring_reset(struct dwc3 *sc)
{
	memset(sc->rx_ring, 0, (RXRING + 1) * sizeof(struct trb));
	memset(sc->tx_ring, 0, (TXRING + 1) * sizeof(struct trb));
	ring_link(sc->rx_ring, RXRING);
	ring_link(sc->tx_ring, TXRING);
	dsb_sy();
	sc->rx_next = 0;
	sc->rx_started = sc->tx_started = 0;
	sc->tx_head = sc->tx_tail = sc->tx_inflight = 0;
	sc->tx_buf_busy = 0;
}

/* start a ring transfer at TRB t, or tell a running one about new TRBs */
static void
ring_kick(struct dwc3 *sc, int ep, struct trb *t, int *started)
{
	int r;

	dsb_sy();	/* uncached TRB stores land before the command */
	if (*started) {
		r = depcmd(sc, ep, CMD_UPDATETRANSFER |
		    CMD_PARAM(sc->xfer_rsc[ep]), 0, 0, 0);
		if (r < 0)
			printf("dwc3: ep%d update transfer failed (%d)\n", ep, r);
		return;
	}
	paddr_t tp = va2pa(t);
	r = depcmd(sc, ep, CMD_STARTTRANSFER, (uint32_t)(tp >> 32),
	    (uint32_t)tp, 0);
	if (r < 0) {
		printf("dwc3: ep%d start ring failed (%d)\n", ep, r);
		return;
	}
	sc->xfer_rsc[ep] = CMD_RSC_IDX((uint32_t)r);
	sc->xfer_active[ep] = 1;
	*started = 1;
}

/* hand RX TRB i (back) to the controller */
static void
rx_arm(struct dwc3 *sc, unsigned i)
{
	struct trb *t = &sc->rx_ring[i];
	uint8_t *buf = sc->net_rx + i * NTB_OUT_MAX;
	paddr_t pa = va2pa(buf);

	/* no dirty line may be written back over what the DMA brings */
	dcache_wbinv_poc((vaddr_t)buf, NTB_OUT_MAX);
	t->bpl = (uint32_t)pa;
	t->bph = (uint32_t)(pa >> 32);
	/* exactly what we advertise: Linux pads full blocks to that size
	 * and ends them without a short packet, so a bigger buffer would
	 * take the start of the next block too */
	t->size = NTB_OUT_MAX;
	dmb_sy();	/* HWO last: the controller may be prefetching */
	*(volatile uint32_t *)&t->ctrl =
	    TRBCTL_NORMAL | TRB_HWO | TRB_IOC | TRB_CSP | TRB_ISP_IMI;
}

static void
net_start_rx(struct dwc3 *sc)
{
	if (sc->net_alt != 1 || sc->rx_started)
		return;
	for (unsigned i = 0; i < RXRING; i++)
		rx_arm(sc, i);
	sc->rx_next = 0;
	ring_kick(sc, EP_NET_OUT, &sc->rx_ring[0], &sc->rx_started);
}

/* every finished RX TRB, in order: parse its block, hand it back */
static void
net_rx_done(struct dwc3 *sc)
{
	unsigned n = 0;
	uint64_t now = ticks, last = p_last_rx_tick;

	if (last) {
		uint64_t gap = now - last;
		if (gap > p_rxgap_max)
			p_rxgap_max = gap;
	}
	p_last_rx_tick = now;
	p_rxdone++;
	while (n < RXRING) {
		struct trb *t = &sc->rx_ring[sc->rx_next];
		if (*(volatile uint32_t *)&t->ctrl & TRB_HWO)
			break;
		dmb_sy();
		uint8_t *buf = sc->net_rx + sc->rx_next * NTB_OUT_MAX;
		uint32_t got = NTB_OUT_MAX -
		    (*(volatile uint32_t *)&t->size & 0xffffff);
		p_rxtrb++;
		p_rxbytes += got;
		if (got) {
			dcache_inv_poc((vaddr_t)buf, got);
			net_rx_ntb(buf, got);
		}
		rx_arm(sc, sc->rx_next);
		sc->rx_next = (sc->rx_next + 1) % RXRING;
		n++;
	}
	if (n > p_rxmaxrun)
		p_rxmaxrun = n;
	if (n)
		ring_kick(sc, EP_NET_OUT, NULL, &sc->rx_started);
}

/* queue TX TRB slot for len bytes at buf; freed buffer index or -1 */
static void
tx_slot(struct dwc3 *sc, uint8_t *buf, uint32_t len, int freebuf)
{
	unsigned i = sc->tx_head;
	struct trb *t = &sc->tx_ring[i];
	paddr_t pa = va2pa(buf);

	t->bpl = (uint32_t)pa;
	t->bph = (uint32_t)(pa >> 32);
	t->size = len;
	p_txbytes += len;
	dmb_sy();
	*(volatile uint32_t *)&t->ctrl = TRBCTL_NORMAL | TRB_HWO | TRB_IOC;
	sc->tx_slot_buf[i] = (int8_t)freebuf;
	sc->tx_head = (i + 1) % TXRING;
	sc->tx_inflight++;
}

static void
net_kick_tx(struct dwc3 *sc)
{
	struct trb *first = NULL;

	if (sc->net_alt != 1)
		return;
	while (sc->net_txq_head != sc->net_txq_tail &&
	    sc->tx_inflight + 2 <= TXRING &&
	    sc->tx_buf_busy != (1U << NTXBUF) - 1) {
		int bi = 0;
		while (sc->tx_buf_busy & (1U << bi))
			bi++;
		uint8_t *b = sc->net_tx + bi * NTB_MAX;
		uint32_t len;

		/* how many queued frames fit: header, table (n entries +
		 * the terminator), frames at 4-byte boundaries */
		unsigned n = 0, q = sc->net_txq_head;
		uint32_t data = 0;
		while (q != sc->net_txq_tail && n < 64) {
			uint32_t fl = (sc->net_txq[q]->m_pkthdr.len + 3) & ~3U;
			uint32_t ndp = 8 + 4 * (n + 2);
			if (NTH16_LEN + ndp + data + fl > sc->ntb_in_max)
				break;
			data += fl;
			n++;
			q = (q + 1) % NET_TXQ;
		}
		uint32_t ndplen = 8 + 4 * (n + 1);
		uint32_t off = NTH16_LEN + ndplen;	/* both multiples of 4 */
		le32enc(b, NTH16_SIG);
		le16enc(b + 4, NTH16_LEN);
		le16enc(b + 6, sc->ntb_seq++);
		le16enc(b + 10, NTH16_LEN);		/* the table follows */
		uint8_t *ndp = b + NTH16_LEN;
		le32enc(ndp, NDP16_SIG);
		le16enc(ndp + 4, ndplen);
		le16enc(ndp + 6, 0);			/* no next table */
		for (unsigned i = 0; i < n; i++) {
			struct mbuf *m = sc->net_txq[sc->net_txq_head];
			uint16_t fl = m->m_pkthdr.len;

			m_copydata(m, 0, fl, b + off);
			m_freem(m);
			le16enc(ndp + 8 + 4 * i, off);
			le16enc(ndp + 10 + 4 * i, fl);
			off += (fl + 3) & ~3U;
			sc->net_txq_head = (sc->net_txq_head + 1) % NET_TXQ;
		}
		le32enc(ndp + 8 + 4 * n, 0);		/* terminator */
		len = off;
		le16enc(b + 8, len);			/* wBlockLength */
		dcache_wb_poc((vaddr_t)b, len);
		sc->tx_buf_busy |= 1U << bi;
		if (first == NULL)
			first = &sc->tx_ring[sc->tx_head];
		/* a block of exactly ntb_in_max ends the host's read by
		 * itself; a shorter multiple of the packet size needs a
		 * zero-length packet after it */
		if ((len % sc->bulk_mps) == 0 && len < sc->ntb_in_max) {
			tx_slot(sc, b, len, -1);
			tx_slot(sc, b, 0, bi);
		} else
			tx_slot(sc, b, len, bi);
	}
	if (first == NULL)
		return;
	if (ecm_txspace)
		ecm_txspace();
	ring_kick(sc, EP_NET_IN, first, &sc->tx_started);
}

/* every finished TX TRB: free its block, then queue more */
static void
net_tx_done(struct dwc3 *sc)
{
	while (sc->tx_inflight) {
		struct trb *t = &sc->tx_ring[sc->tx_tail];
		if (*(volatile uint32_t *)&t->ctrl & TRB_HWO)
			break;
		if (sc->tx_slot_buf[sc->tx_tail] >= 0)
			sc->tx_buf_busy &= ~(1U << sc->tx_slot_buf[sc->tx_tail]);
		p_txtrb++;
		sc->tx_tail = (sc->tx_tail + 1) % TXRING;
		sc->tx_inflight--;
	}
	net_kick_tx(sc);
}

/*
 * Link notifications: CONNECTION_SPEED_CHANGE, then NETWORK_CONNECTION
 * once that one is sent (Linux's gadget does the same; Windows wants the
 * speed before it shows the link up).
 */
#define NTF_SPEED	1
#define NTF_CONNECT	2
static void
net_notify(struct dwc3 *sc, int what)
{
	uint8_t *n = sc->net_ntf;
	uint32_t len = 8;

	memset(n, 0, 16);
	n[0] = 0xa1;			/* class, interface, device-to-host */
	n[4] = NET_IFACE_COMM;
	if (what == NTF_SPEED) {
		n[1] = 0x2a;		/* CONNECTION_SPEED_CHANGE */
		n[6] = 8;		/* wLength */
		/* down, up: what Linux's f_ncm reports per speed */
		uint32_t bps = sc->ss ? 13U * 1024 * 8 * 1000 * 8 : 480000000;
		le32enc(n + 8, bps);
		le32enc(n + 12, bps);
		len = 16;
		sc->net_ntf_next = NTF_CONNECT;
	} else {
		n[1] = 0x00;		/* NETWORK_CONNECTION */
		n[2] = 1;		/* connected */
		sc->net_ntf_next = 0;
	}
	dcache_wb_poc((vaddr_t)n, len);
	trb_start(sc, EP_NET_NOTIFY, sc->net_ntf_trb, va2pa(n), len,
	    TRBCTL_NORMAL);
}

/* the first few dropped transfer blocks are logged with why */
static int ntb_bad_logged;
static void
ntb_bad(const uint8_t *b, uint32_t got, const char *why)
{
	if (ntb_bad_logged++ >= 8)
		return;
	printf("dwc3: NCM block dropped (%s), %u bytes:", why, got);
	for (uint32_t i = 0; i < 16 && i < got; i++)
		printf(" %02x", b[i]);
	printf("\n");
}

/*
 * Hand each datagram of the received NTB16s to the network side.  A
 * transfer may hold more than one block (a block of exactly the size we
 * asked for ends without a short packet, so the next one follows in the
 * same transfer).  Anything malformed drops the rest of the transfer.
 */
static void
net_rx_ntb(const uint8_t *b, uint32_t got)
{
	while (got >= NTH16_LEN) {
		if (le32dec(b) != NTH16_SIG || le16dec(b + 4) != NTH16_LEN) {
			ntb_bad(b, got, "no NTH16");
			return;
		}
		p_rxntb++;
		uint32_t blen = le16dec(b + 8);
		if (blen == 0 || blen > got)	/* 0: runs to the end */
			blen = got;
		if (blen < NTH16_LEN) {
			ntb_bad(b, got, "short block");
			return;
		}
		uint32_t ndp = le16dec(b + 10);
		for (int tables = 0; ndp != 0 && tables < 8; tables++) {
			if ((ndp & 3) || ndp + 16 > blen ||
			    le32dec(b + ndp) != NDP16_SIG) {
				ntb_bad(b, got, "bad NDP16");
				return;
			}
			uint32_t nlen = le16dec(b + ndp + 4);
			if (nlen < 16 || ndp + nlen > blen) {
				ntb_bad(b, got, "NDP16 length");
				return;
			}
			for (uint32_t e = 8; e + 4 <= nlen; e += 4) {
				uint32_t at = le16dec(b + ndp + e);
				uint32_t fl = le16dec(b + ndp + e + 2);
				if (at == 0 || fl == 0)
					break;
				if (fl < 14 || at + fl > blen) {
					ntb_bad(b, got, "datagram bounds");
					return;
				}
				if (ecm_input) {
					ecm_input(b + at, fl);
					p_rxframes++;
				}
			}
			ndp = le16dec(b + ndp + 6);
		}
		blen = (blen + 3) & ~3U;
		if (blen >= got)
			return;
		b += blen;
		got -= blen;
	}
}

static void
net_set_alt(struct dwc3 *sc, int alt)
{
	if (sc->net_alt == 1 && alt != 1) {
		ep_end(sc, EP_NET_OUT);
		ep_end(sc, EP_NET_IN);
		ep_end(sc, EP_NET_NOTIFY);
		net_ring_reset(sc);
		sc->net_ntf_next = 0;
		for (; sc->net_txq_head != sc->net_txq_tail;
		    sc->net_txq_head = (sc->net_txq_head + 1) % NET_TXQ)
			m_freem(sc->net_txq[sc->net_txq_head]);
		if (ecm_txspace)
			ecm_txspace();	/* no frame's end will */
	}
	sc->net_alt = alt;
	ecm_up = alt == 1;
	if (alt == 1) {
		sc->ntb_seq = 0;
		net_start_rx(sc);
		net_notify(sc, NTF_SPEED);
		net_kick_tx(sc);
	}
	if (usbdebug)
		printf("dwc3: NCM link %s\n", alt == 1 ? "up" : "down");
}

int
ecm_present(void)
{
	return sc0 != NULL;
}

/*
 * Is anybody at the other end?  A PC that is switched off or asleep often
 * goes on feeding the cable, so there is no disconnect: the bus is
 * suspended, with the network interface still open.
 */
int
ecm_linkup(void)
{
	return ecm_up && DSTS_LINKST(rd(sc0, DSTS)) != LINKST_SUSPEND;
}

/* How many more frames ecm_output() takes. */
int
ecm_room(void)
{
	struct dwc3 *sc = sc0;
	int n;

	if (sc == NULL)
		return NET_TXQ;		/* it refuses them itself */
	spin_lock(&sc->lock);
	n = (sc->net_txq_head + NET_TXQ - 1 - sc->net_txq_tail) % NET_TXQ;
	spin_unlock(&sc->lock);
	return n;
}

/*
 * Queue one Ethernet frame (header included, at most ETHER_MAX_LEN) for the
 * host.  Returns 0 and keeps the mbuf, or an error and leaves it alone.
 */
int
ecm_output(struct mbuf *m)
{
	struct dwc3 *sc = sc0;
	int err = 0;

	if (sc == NULL)
		return EINVAL;
	spin_lock(&sc->lock);
	unsigned n = (sc->net_txq_tail + 1) % NET_TXQ;
	if (!ecm_up)
		err = ENETDOWN;
	else if (n == sc->net_txq_head)
		err = ENOBUFS;
	else {
		sc->net_txq[sc->net_txq_tail] = m;
		sc->net_txq_tail = n;
		p_txframes++;
		unsigned h = (n + NET_TXQ - sc->net_txq_head) % NET_TXQ;
		if (h > p_txq_hwm)
			p_txq_hwm = h;
		net_kick_tx(sc);
	}
	spin_unlock(&sc->lock);
	return err;
}

static unsigned	nev_rx, nev_tx;

static void
data_event(struct dwc3 *sc, int ep, int evt)
{
	if (ep == EP_NET_OUT) {
		nev_rx++;
		p_evtout++;
	} else if (ep == EP_NET_IN) {
		nev_tx++;
		p_evtin++;
	}
	if ((ep == EP_NET_OUT || ep == EP_NET_IN) &&
	    (evt == DEPEVT_XFERINPROGRESS || evt == DEPEVT_XFERCOMPLETE)) {
		if (evt == DEPEVT_XFERCOMPLETE) {	/* not expected: no LST */
			sc->xfer_active[ep] = 0;
			if (ep == EP_NET_OUT)
				sc->rx_started = 0;
			else
				sc->tx_started = 0;
		}
		if (ep == EP_NET_OUT)
			net_rx_done(sc);
		else
			net_tx_done(sc);
		return;
	}
	if (evt != DEPEVT_XFERCOMPLETE)
		return;
	sc->xfer_active[ep] = 0;
	if (ep == EP_DATA_OUT) {
		dcache_inv_poc((vaddr_t)sc->out_trb, sizeof(struct trb));
		uint32_t left = sc->out_trb->size & 0xffffff;
		uint32_t got = sc->rx_req - left;
		dcache_inv_poc((vaddr_t)sc->rx_buf, got ? got : 1);
		sc->rx_off = 0;
		sc->rx_len = got;
		acm_push_rx(sc);
	} else if (ep == EP_DATA_IN) {
		sc->tx_busy = 0;
		acm_kick_tx(sc);
	} else if (ep == EP_NET_NOTIFY) {
		if (sc->net_ntf_next && sc->net_alt == 1)
			net_notify(sc, sc->net_ntf_next);
	}
}

/* ---- events ---- */

static void
dev_event(struct dwc3 *sc, uint32_t e)
{
	int type = (e >> 8) & 0xf;

	switch (type) {
	case EVT_DEV_RESET:
		wr(sc, DCFG, rd(sc, DCFG) & ~DCFG_DEVADDR_MASK);
		if (sc->configured) {
			/* end data transfers */
			ep_end(sc, EP_DATA_OUT);
			ep_end(sc, EP_DATA_IN);
			ep_end(sc, EP_NOTIFY_IN);
			net_set_alt(sc, 0);
		}
		sc->configured = 0;
		sc->dtr = 0;
		ep0_restart(sc);
		break;
	case EVT_DEV_CONNECT_DONE: {
		int ss = (rd(sc, DSTS) & DSTS_CONNECTSPD) == DSTS_SUPERSPEED;
		if (ss != sc->ss || usbdebug)
			printf("dwc3: link at %s speed (dsts %#x ltssm %#x)\n",
			    ss ? "super" : "high", rd(sc, DSTS), rd(sc, 0xc164));
		sc->ss = ss;
		sc->bulk_mps = ss ? SS_BULK_MPS : HS_BULK_MPS;
		sc->ep0_mps = ss ? 512 : 64;
		if (ss && !sc->configured && sc->ss_since == 0)
			sc->ss_since = ticks ? ticks : 1;
		ep_config(sc, EP0OUT, EPTYPE_CONTROL, sc->ep0_mps, 1);
		ep_config(sc, EP0IN, EPTYPE_CONTROL, sc->ep0_mps, 1);
		break;
	}
	case EVT_DEV_DISCONNECT:
		if (sc->configured) {
			ep_end(sc, EP_DATA_OUT);
			ep_end(sc, EP_DATA_IN);
			ep_end(sc, EP_NOTIFY_IN);
			net_set_alt(sc, 0);
		}
		sc->net_alt = 0;
		ecm_up = 0;
		sc->configured = 0;
		sc->ss_since = 0;
		sc->dtr = 0;
		ep0_restart(sc);
		break;
	}
}

static unsigned	nintr, nevents, nzero, logged;

static int
dwc3_intr(void *arg, struct trapframe *tf)
{
	struct dwc3 *sc = arg;
	uint32_t count;

	if (++nintr > 20000 && nevents == 0) {
		printf("dwc3: interrupt storm, no events delivered; "
		    "GEVNTCOUNT %#x, disabling irq\n", rd(sc, GEVNTCOUNT));
		intr_disable_irq(sc->irq);
		return 1;
	}

	spin_lock(&sc->lock);
	wr(sc, GEVNTSIZ, GEVNTSIZ_INTMASK | EVTBUF_SIZE);
	while ((count = rd(sc, GEVNTCOUNT) & 0xfffc) != 0) {
		for (uint32_t done = 0; done < count; done += 4) {
			dcache_inv_poc((vaddr_t)(sc->evt + sc->evt_pos), 4);
			uint32_t e = *(volatile uint32_t *)(sc->evt +
			    sc->evt_pos);
			sc->evt_pos = (sc->evt_pos + 4) % EVTBUF_SIZE;
			if (e == 0) {
				if (nzero++ < 4)
					printf("dwc3: zero event: event-buffer "
					    "DMA not reaching RAM (SMMU?)\n");
				continue;
			}
			nevents++;
			if (usbdebug && logged < 24) {
				logged++;
				printf("dwc3: evt %08x\n", e);
			}
			if (e & 1) {
				if (((e >> 1) & 0x7f) == 0)
					dev_event(sc, e);
			} else {
				int ep = (e >> 1) & 0x1f;
				int evt = (e >> 6) & 0xf;
				int st = (e >> 12) & 0xf;
				if (ep <= 1)
					ep0_event(sc, ep, evt, st);
				else
					data_event(sc, ep, evt);
			}
		}
		wr(sc, GEVNTCOUNT, count);
	}
	wr(sc, GEVNTSIZ, EVTBUF_SIZE);
	spin_unlock(&sc->lock);
	return 1;
}

/* ---- console hook ---- */

static void
acm_cnputc(void *arg, int c)
{
	struct dwc3 *sc = arg;
	unsigned n = (sc->txq_tail + 1) % sizeof(sc->txq);

	if (n == sc->txq_head)
		return;			/* full: drop */
	sc->txq[sc->txq_tail] = (char)c;
	sc->txq_tail = n;
	if (c == '\n' && spin_trylock(&sc->lock)) {
		acm_kick_tx(sc);
		spin_unlock(&sc->lock);
	}
}

static int
acm_cngetc(void *arg)
{
	return -1;			/* input arrives via interrupts */
}

static struct consdev acm_cons = { "ttyACM", acm_cnputc, acm_cngetc, NULL };

/* periodic flush of partial lines (called from the clock tick) */
/*
 * A SuperSpeed link that connects but never gets configured (a bad
 * cable, a hub or host that can't cope) would cost us the console: after
 * SS_GIVEUP seconds, drop off the bus and come back at high speed.
 */
#define SS_GIVEUP	15
static void
ss_fallback(struct dwc3 *sc)
{
	uint32_t v;

	printf("dwc3: SuperSpeed link not configured after %d s, "
	    "reconnecting at high speed\n", SS_GIVEUP);
	sc->ss_fallback = 1;
	sc->ss_since = 0;
	wr(sc, DCTL, rd(sc, DCTL) & ~DCTL_RUN_STOP);
	for (int i = 0; i < 1000 && !(rd(sc, DSTS) & DSTS_DEVCTRLHLT); i++)
		delay(10);
	v = rd(sc, DCFG) & ~DCFG_SPEED_MASK;
	wr(sc, DCFG, v | DCFG_HIGHSPEED);
	wr(sc, DCTL, rd(sc, DCTL) | DCTL_RUN_STOP);
}

/* "ringdebug": ring state once a second while traffic is flowing */
static void
ring_dump(struct dwc3 *sc)
{
	static unsigned last_rx, last_tx, quiet;
	unsigned rxh = 0;

	if (nev_rx == last_rx && nev_tx == last_tx && quiet++ > 3)
		return;
	if (nev_rx != last_rx || nev_tx != last_tx)
		quiet = 0;
	last_rx = nev_rx;
	last_tx = nev_tx;
	for (int i = 0; i < RXRING; i++) {
		if (sc->rx_ring[i].ctrl & TRB_HWO)
			rxh |= 1U << i;
	}
	char line[200];
	void msgbuf_putc(int);
	snprintf(line, sizeof(line),
	    "ring: rx ev %u next %u hwo %04x act %d | tx ev %u h %u t %u "
	    "in %u busy %x act %d txq %u/%u | dsts %#x\n", nev_rx,
	    sc->rx_next, rxh, sc->xfer_active[EP_NET_OUT], nev_tx,
	    sc->tx_head, sc->tx_tail, sc->tx_inflight, sc->tx_buf_busy,
	    sc->xfer_active[EP_NET_IN], sc->net_txq_head, sc->net_txq_tail,
	    rd(sc, DSTS));
	for (char *c = line; *c; c++)	/* log only: keep the console quiet */
		msgbuf_putc(*c);
}

/* "ncmdebug": per-second delta of the dwc3 counters, to the msgbuf */
static void
perf_dump(struct dwc3 *sc)
{
	static int ncmdebug = -1;
	static uint64_t l_nintr, l_nev, l_rxtrb, l_txtrb, l_rxbytes,
	    l_txbytes, l_rxframes, l_txframes, l_depcmd, l_depcmdpoll,
	    l_rxdone, l_rxntb, l_evtout, l_evtin;
	uint64_t nintr_ = nintr, nevents_ = nevents;
	char line[320];
	void msgbuf_putc(int);

	if (ncmdebug < 0)
		ncmdebug = cmdline_get("ncmdebug") != NULL;
	if (!ncmdebug)
		return;
	/* only while the link is moving */
	if (p_rxtrb == l_rxtrb && p_txtrb == l_txtrb &&
	    nintr_ == l_nintr && p_rxdone == l_rxdone)
		return;
	snprintf(line, sizeof(line),
	    "ncmdbg: irq %llu ev %llu | rxdone %llu trb %llu B %llu "
	    "ntb %llu fr %llu maxrun %u gap %llu | tx trb %llu B %llu "
	    "fr %llu q %u | evt o %llu i %llu | depc %llu poll %llu\n",
	    nintr_ - l_nintr, nevents_ - l_nev,
	    p_rxdone - l_rxdone, p_rxtrb - l_rxtrb,
	    p_rxbytes - l_rxbytes, p_rxntb - l_rxntb,
	    p_rxframes - l_rxframes, p_rxmaxrun, p_rxgap_max,
	    p_txtrb - l_txtrb, p_txbytes - l_txbytes,
	    p_txframes - l_txframes, p_txq_hwm,
	    p_evtout - l_evtout, p_evtin - l_evtin,
	    p_depcmd - l_depcmd, p_depcmdpoll - l_depcmdpoll);
	l_nintr = nintr_; l_nev = nevents_;
	l_rxtrb = p_rxtrb; l_txtrb = p_txtrb;
	l_rxbytes = p_rxbytes; l_txbytes = p_txbytes;
	l_rxframes = p_rxframes; l_txframes = p_txframes;
	l_depcmd = p_depcmd; l_depcmdpoll = p_depcmdpoll;
	l_rxdone = p_rxdone; l_rxntb = p_rxntb;
	l_evtout = p_evtout; l_evtin = p_evtin;
	p_rxmaxrun = 0;
	p_rxgap_max = 0;
	p_txq_hwm = 0;
	for (char *c = line; *c; c++)	/* log only: keep the console quiet */
		msgbuf_putc(*c);
}

/* Is there output that only a tick will send?  (Else its end interrupts.) */
int
dwc3_tick_busy(void)
{
	struct dwc3 *sc = sc0;

	return sc && sc->configured && !sc->tx_busy &&
	    sc->txq_head != sc->txq_tail;
}

void
dwc3_tick(void)
{
	extern int tick_second;
	struct dwc3 *sc = sc0;
	static int ringdebug = -1;

	if (sc && tick_second)
		perf_dump(sc);

	if (ringdebug < 0)
		ringdebug = cmdline_get("ringdebug") != NULL;
	if (sc && ringdebug && tick_second && spin_trylock(&sc->lock)) {
		ring_dump(sc);
		spin_unlock(&sc->lock);
	}

	if (sc && sc->ss_since && !sc->ss_fallback &&
	    ticks - sc->ss_since > (uint64_t)SS_GIVEUP * hz &&
	    spin_trylock(&sc->lock)) {
		if (sc->ss_since && !sc->configured)
			ss_fallback(sc);
		sc->ss_since = 0;
		spin_unlock(&sc->lock);
	}

	if (sc && sc->configured && !sc->tx_busy &&
	    sc->txq_head != sc->txq_tail && spin_trylock(&sc->lock)) {
		acm_kick_tx(sc);
		spin_unlock(&sc->lock);
	}
}

/* ---- attach ---- */

static int
core_init(struct dwc3 *sc)
{
	uint32_t id = rd(sc, GSNPSID), v;

	printf("dwc3: core id %#x\n", id);
	if ((id & 0xffff0000) != 0x55330000 && (id & 0xffff0000) != 0x33310000) {
		printf("dwc3: unexpected id, giving up\n");
		return -1;
	}
	/*
	 * No GCTL/PHY soft reset: with the USB3 PHY unpowered that hangs
	 * the register interface (seen on the board as an SoC crash dump).
	 * The GCC block reset already reset the controller; Linux also only
	 * uses DCTL.CSFTRST on this core revision.
	 */
	printf("dwc3: gctl %#x gusb2phycfg %#x gusb3pipectl %#x\n",
	    rd(sc, GCTL), rd(sc, GUSB2PHYCFG), rd(sc, GUSB3PIPECTL));
	v = rd(sc, GCTL);
	v &= ~(GCTL_SCALEDOWN_MASK | GCTL_DSBLCLKGTNG | GCTL_PRTCAP_MASK);
	v |= GCTL_PRTCAPDIR(2);		/* device */
	wr(sc, GCTL, v);

	/* quirks from the board DT: no U2 PHY suspend, no ENBLSLPM */
	wr(sc, GUSB2PHYCFG, rd(sc, GUSB2PHYCFG) & ~(U2_SUSPHY | U2_ENBLSLPM));
	if (sc->ss_phy) {
		/* as Linux's dwc3_ss_phy_setup; parkmode-disable-ss-quirk */
		wr(sc, GUSB3PIPECTL, rd(sc, GUSB3PIPECTL) &
		    ~(U3_UX_EXIT_PX | U3_SUSPHY));
		wr(sc, GUCTL1, rd(sc, GUCTL1) | GUCTL1_PARKMODE_DISABLE_SS);
	}

	printf("dwc3: device mode set\n");
	/* device soft reset */
	wr(sc, DCTL, DCTL_CSFTRST);
	for (int i = 0; i < 5000 && (rd(sc, DCTL) & DCTL_CSFTRST); i++)
		delay(100);
	if (rd(sc, DCTL) & DCTL_CSFTRST) {
		printf("dwc3: device soft reset stuck\n");
		return -1;
	}

	printf("dwc3: soft reset done\n");
	/* event buffer */
	wr(sc, GEVNTADRLO, (uint32_t)sc->evt_pa);
	wr(sc, GEVNTADRHI, (uint32_t)(sc->evt_pa >> 32));
	wr(sc, GEVNTSIZ, EVTBUF_SIZE);
	wr(sc, GEVNTCOUNT, rd(sc, GEVNTCOUNT) & 0xfffc);

	v = rd(sc, DCFG);
	v &= ~(DCFG_SPEED_MASK | DCFG_DEVADDR_MASK | DCFG_LPM_CAP |
	    DCFG_NUMP_MASK);
	v |= sc->ss_phy ? DCFG_SUPERSPEED : DCFG_HIGHSPEED;
	{
		/* receive buffers the host may burst into (Linux's
		 * dwc3_gadget_setup_nump) */
		uint32_t ram2 = rd(sc, GHWPARAMS7) >> 16;
		uint32_t mdw = (rd(sc, GHWPARAMS0) >> 8) & 0xff;
		uint32_t nump = (ram2 * mdw / 8 - 24 - 16) / 1024;
		v |= DCFG_NUMP(nump > 16 ? 16 : nump);
		printf("dwc3: %s, nump %u\n", sc->ss_phy ? "super speed" :
		    "high speed only", nump > 16 ? 16 : nump);
	}
	wr(sc, DCFG, v);
	wr(sc, DEVTEN, (1U << 0) | (1U << 1) | (1U << 2));

	printf("dwc3: event buffer at %#lx\n", sc->evt_pa);
	/*
	 * DMA self-test: a command with "interrupt on completion" makes the
	 * controller DMA one event into the buffer.  If that never shows up
	 * in RAM, the SMMU path is wrong; stop here instead of storming.
	 */
	dcache_wbinv_poc((vaddr_t)sc->evt, PAGE_SIZE);
	if (depcmd(sc, EP0OUT, CMD_DEPSTARTCFG | CMD_CMDIOC, 0, 0, 0) < 0)
		printf("dwc3: DEPSTARTCFG failed\n");
	{
		uint32_t cnt = 0, e;
		for (int i = 0; i < 100 && cnt == 0; i++) {
			cnt = rd(sc, GEVNTCOUNT) & 0xfffc;
			delay(100);
		}
		dcache_inv_poc((vaddr_t)sc->evt, 16);
		e = *(volatile uint32_t *)sc->evt;
		printf("dwc3: DMA self-test: GEVNTCOUNT %u, first event %#x\n",
		    cnt, e);
		qcsmmu_report();
		if (cnt)
			wr(sc, GEVNTCOUNT, cnt);
		sc->evt_pos = cnt % EVTBUF_SIZE;
		if (cnt == 0 || e == 0) {
			printf("dwc3: DMA from the controller does not reach "
			    "RAM; USB disabled\n");
			return -1;
		}
		printf("dwc3: DMA works\n");
	}
	printf("dwc3: startcfg done\n");
	ep_config(sc, EP0OUT, EPTYPE_CONTROL, 64, 0);
	ep_config(sc, EP0IN, EPTYPE_CONTROL, 64, 0);
	printf("dwc3: ep0 configured\n");
	wr(sc, DALEPENA, (1U << EP0OUT) | (1U << EP0IN));
	ep0_setup_stage(sc);

	printf("dwc3: ep0 armed, starting\n");
	wr(sc, DCTL, rd(sc, DCTL) | DCTL_RUN_STOP);
	for (int i = 0; i < 1000 && (rd(sc, DSTS) & DSTS_DEVCTRLHLT); i++)
		delay(100);
	return 0;
}

static int
dwc3_attach(struct device *self, struct fdt_attach_args *fa)
{
	struct dwc3 *sc;
	int node = fa->fa_node, glue = OF_parent(node), type, n;
	struct fdt_reg reg;
	uint32_t phys[2], iommu[3];

	if (!OF_is_compatible(glue, "qcom,dwc3")) {
		printf("not on a Qualcomm glue, skipped\n");
		return -1;
	}
	usbdebug = cmdline_get("usbdebug") != NULL;
	if (cmdline_get("nousb")) {
		printf("disabled by nousb\n");
		return -1;
	}
	printf("DWC3 USB device controller\n");
	sc = malloc(sizeof(*sc), M_DEVBUF, M_WAITOK | M_ZERO);
	sc->line_coding[0] = 0x00;	/* 115200 8N1 */
	sc->line_coding[1] = 0xc2;
	sc->line_coding[2] = 0x01;
	sc->line_coding[6] = 8;

	if (qcgcc_usb_enable() != 0) {
		printf("dwc3: no clock controller\n");
		return -1;
	}
	if (OF_getpropintarray(node, "iommus", iommu, sizeof(iommu)) >= 8)
		qcsmmu_bypass(iommu[0], iommu[1]);
	sc->bulk_mps = HS_BULK_MPS;
	sc->ep0_mps = 64;
	ss_cfg_build();
	n = OF_getpropintarray(node, "phys", phys, sizeof(phys));
	if (n >= 4) {
		int pn = OF_getnodebyphandle(phys[0]);
		if (pn == 0 || qusb2phy_init(pn) != 0)
			printf("dwc3: HS PHY init failed, continuing\n");
	}
	/*
	 * SuperSpeed is opt-in ("usbss"): on the UNO Q the SS lanes pass
	 * through the ANX7625's crossbar, which only its own firmware (OCM)
	 * switches, and that firmware does not load here (see qci2c.c), so
	 * the link always ends up at high speed anyway.
	 */
	if (n >= 8 && cmdline_get("usbss")) {
		int pn = OF_getnodebyphandle(phys[1]);
		if (pn != 0 && OF_is_compatible(pn, "qcom,qcm2290-qmp-usb3-phy") &&
		    qmpphy_init(pn) == 0)
			sc->ss_phy = 1;
		else
			printf("dwc3: no USB3 PHY, high speed only\n");
	}

	if (fdt_get_reg(fdt_node(glue), 0, &reg))
		return -1;
	sc->qs = pmap_mapdev(reg.addr, reg.size);
	if (!sc->ss_phy) {
		/* HS only: clock the pipe interface from UTMI */
		mmio_write32(sc->qs + QS_GENERAL_CFG,
		    mmio_read32(sc->qs + QS_GENERAL_CFG) | PIPE_UTMI_CLK_DIS);
		delay(100);
		mmio_write32(sc->qs + QS_GENERAL_CFG,
		    mmio_read32(sc->qs + QS_GENERAL_CFG) | PIPE_UTMI_CLK_SEL |
		    PIPE3_PHYSTATUS_SW);
		delay(100);
		mmio_write32(sc->qs + QS_GENERAL_CFG,
		    mmio_read32(sc->qs + QS_GENERAL_CFG) & ~PIPE_UTMI_CLK_DIS);
	} else {
		/* the pipe clock comes from the QMP PHY (the firmware may
		 * have left the UTMI selection on) */
		mmio_write32(sc->qs + QS_GENERAL_CFG,
		    mmio_read32(sc->qs + QS_GENERAL_CFG) &
		    ~(PIPE_UTMI_CLK_SEL | PIPE3_PHYSTATUS_SW));
	}
	/* force VBUS valid */
	mmio_write32(sc->qs + QS_SS_PHY_CTRL,
	    mmio_read32(sc->qs + QS_SS_PHY_CTRL) | LANE0_PWR_PRESENT);
	mmio_write32(sc->qs + QS_HS_PHY_CTRL,
	    mmio_read32(sc->qs + QS_HS_PHY_CTRL) | UTMI_OTG_VBUS_VALID |
	    SW_SESSVLD_SEL);

	if (fdt_get_reg(fdt_node(node), 0, &reg))
		return -1;
	sc->base = pmap_mapdev(reg.addr, reg.size);

	sc->evt_pa = uvm_page_alloc_pa(UVM_ZERO);
	sc->ep0_pa = uvm_page_alloc_pa(UVM_ZERO);
	sc->bulk_pa = uvm_page_alloc_pa(UVM_ZERO);
	sc->rx_pa = uvm_page_alloc_pa(UVM_ZERO);
	sc->tx_pa = uvm_page_alloc_pa(UVM_ZERO);
	sc->evt = (uint8_t *)PHYS_TO_DMAP(sc->evt_pa);
	sc->ep0 = (uint8_t *)PHYS_TO_DMAP(sc->ep0_pa);
	sc->ep0_trb = (struct trb *)sc->ep0;
	sc->setup_buf = sc->ep0 + 64;
	sc->ep0_buf = sc->ep0 + 128;
	sc->out_trb = (struct trb *)PHYS_TO_DMAP(sc->bulk_pa);
	sc->in_trb = sc->out_trb + 4;
	sc->rx_buf = (uint8_t *)PHYS_TO_DMAP(sc->rx_pa);
	sc->tx_buf = (uint8_t *)PHYS_TO_DMAP(sc->tx_pa);
	sc->net_ntf_trb = sc->out_trb + 16;
	sc->net_ntf = (uint8_t *)sc->out_trb + 1024;
	sc->net_rx = (uint8_t *)PHYS_TO_DMAP(uvm_pages_alloc(RXBUF_ORDER, UVM_ZERO));
	sc->net_tx = (uint8_t *)PHYS_TO_DMAP(uvm_pages_alloc(TXBUF_ORDER, UVM_ZERO));
	/*
	 * Both rings in one page, (16 + 1) * 16 bytes each, mapped
	 * uncached: four TRBs share a cache line, so writing one back would
	 * also write our stale copy of a neighbour over the controller's
	 * completion of it (HWO cleared, residue), and that TRB then looks
	 * unfinished forever.  The DMAP alias is never touched again.
	 */
	paddr_t ring_pa = uvm_page_alloc_pa(UVM_ZERO);
	dcache_wbinv_poc(PHYS_TO_DMAP(ring_pa), PAGE_SIZE);
	sc->rx_ring = (struct trb *)pmap_mapdev_attr(ring_pa, PAGE_SIZE,
	    PMAP_CACHE_NC);
	sc->tx_ring = sc->rx_ring + 64;
	net_ring_reset(sc);
	dcache_wbinv_poc((vaddr_t)sc->evt, PAGE_SIZE);

	if (core_init(sc) != 0)
		return -1;
	sc->irq = fdt_intr_decode(node, 0, &type);
	if (sc->irq > 0)
		intr_establish(sc->irq, type, dwc3_intr, sc, "dwc3");
	sc0 = sc;
	uart_rxwake = acm_rxwake;
	acm_cons.cn_arg = sc;
	cn_register(&acm_cons);
	printf("dwc3: CDC-ACM console ready (irq %d), plug the USB-C cable "
	    "into a PC\n", sc->irq);
	if (sc->ss_phy && cmdline_get("anxswitch"))
		anxsweep_start();
	return 0;
}

static const char *const dwc3_compat[] = { "snps,dwc3", NULL };
static const struct cfdriver dwc3_cd = {
	"usbf", dwc3_compat, sizeof(struct device), dwc3_attach, 0, 5, CD_DEFER
};
DRIVER(dwc3_cd);
