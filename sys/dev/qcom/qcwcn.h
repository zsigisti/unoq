/* The parts of the WCN3990 Wi-Fi driver.  MIT license, see LICENSE. */
#ifndef _DEV_QCWCN_H_
#define _DEV_QCWCN_H_

#define WCN_NCE		12
#define WCN_CE_BUF	2048
#define WCN_NTX		256		/* data frames on their way out */
#define WCN_NMGT	16		/* management frames, too */
#define WCN_TX_BUF	2048
#define WCN_NRX		1024		/* received frames: ring size */
#define WCN_RX_BUF	2048

/* one direction of a copy engine */
struct wcn_ring {
	volatile struct wcn_desc {
		uint32_t	addr, hi;
		uint16_t	len, flags;
		uint32_t	hash;
	}		*desc;		/* uncached */
	paddr_t		 desc_pa;
	uint8_t		*buf;		/* n buffers of WCN_CE_BUF */
	paddr_t		 buf_pa;
	uint32_t	 n, sw, wr;
};

struct wcn_mem {			/* uncached memory */
	uint8_t		*va;
	paddr_t		 pa;
};

enum { EP_CTRL, EP_WMI, EP_HTT, NEP };

struct wcn {
	struct ieee80211com sc_ic;	/* first: net80211 casts */
	/*
	 * ic_if.if_drvlock covers all of this but the next few lines: the
	 * driver's thread takes it to work, the network stack around if_ioctl.
	 */
	struct mutex	 mtx;
	uint32_t	 pending;	/* copy engines that interrupted */
	int		 work;		/* something else to do */
	int		 parked;	/* the thread waits for a new start */

	vaddr_t		 base;		/* registers */
	struct wcn_ring	 tx[WCN_NCE], rx[WCN_NCE];
	volatile uint32_t *rri;		/* read indices, by the hardware */
	paddr_t		 rri_pa;
	volatile int	 dead;		/* no firmware: hands off */
	int		 usable;	/* the interface has a firmware */
	/* HTC */
	struct { uint8_t id, seq; } ep[NEP];
	int		 credits, credit_size;
	uint8_t		 ctl[128];	/* last answer on endpoint 0 */
	volatile int	 ctl_len;

	/* what the firmware has told */
	volatile int	 service_ready, ready, htt_ready, peer_mapped;
	volatile int	 vdev_started, vdev_stopped, key_done, peer_deleted;
	int		 vdev_status;
	volatile int	 scan_done, beacon_lost, kicked;
	uint32_t	 services[32];
	uint32_t	 ht_cap, vht_cap, vht_mcs;
	uint32_t	 nmemreq, memreq[8][4];
	struct { paddr_t pa; size_t size; } fwmem[8];	/* what it got */
	uint8_t		 mac[ETHER_ADDR_LEN];

	/* received frames */
	volatile uint64_t *rx_ring;
	volatile uint32_t *rx_alloc;	/* how far we have filled it */
	paddr_t		 rx_ring_pa, rx_alloc_pa, rx_pa;
	uint32_t	 rx_wr;
	int		 rx_hwdec;
	struct mbuf_list rx_list;	/* for net80211 */
	/* frames to send */
	struct wcn_mem	 txhdr, txext, txbuf, mgtbuf;
	uint16_t	 tx_free[WCN_NTX];
	int		 tx_nfree;
	uint32_t	 mgt_busy;
	uint32_t	 tx_stat[8];	/* by what became of them */
	uint32_t	 rx_bad, rx_odd;

	/* the join */
	int		 scanning, vdev_on, vdev_up, have_peer;
	uint8_t		 peer[ETHER_ADDR_LEN];
	int		 ns_want, ns_state, ns_arg;
	int		(*sc_newstate)(struct ieee80211com *,
			    enum ieee80211_state, int);
};

/* qcwcn.c: the transport */
int	 wcn_hw_start(struct wcn *);
void	 wcn_hw_off(struct wcn *);	/* no firmware: hands off */
void	 wcn_service(struct wcn *);	/* handle what has come in */
int	 wcn_wait(struct wcn *, volatile int *flag, int ms);
void	 wcn_wakeup(struct wcn *);
int	 wcn_htc_send(struct wcn *, int ep, const void *, size_t);
int	 wcn_htt_data(struct wcn *, paddr_t hdr, size_t hlen, paddr_t data,
	    size_t dlen);
void	*wcn_dma_alloc(size_t, paddr_t *);	/* uncached, zeroed */

/* qcwcn_fw.c: messages to and from the firmware */
struct wcn_chan {
	uint32_t	freq, center, flags;
	uint8_t		mode, power;
};
void	 wcn_wmi_input(struct wcn *, const uint8_t *, size_t);
void	 wcn_htt_input(struct wcn *, const uint8_t *, size_t);
int	 wcn_fw_start(struct wcn *);
int	 wcn_wmi_hang(struct wcn *);
int	 wcn_wmi_chan_list(struct wcn *, const struct wcn_chan *, int);
int	 wcn_wmi_scan(struct wcn *, const uint16_t *freqs, int n,
	    const uint8_t *ssid, int ssid_len);
int	 wcn_wmi_scan_stop(struct wcn *);
int	 wcn_wmi_vdev_create(struct wcn *);
int	 wcn_wmi_vdev_start(struct wcn *, const struct wcn_chan *, int bintval,
	    int dtim);
int	 wcn_wmi_vdev_stop(struct wcn *);
int	 wcn_wmi_vdev_up(struct wcn *, int aid, const uint8_t *bssid);
int	 wcn_wmi_vdev_down(struct wcn *);
int	 wcn_wmi_vdev_param(struct wcn *, int id, uint32_t);
int	 wcn_wmi_pdev_param(struct wcn *, int id, uint32_t);
int	 wcn_wmi_peer_create(struct wcn *, const uint8_t *);
int	 wcn_wmi_peer_delete(struct wcn *, const uint8_t *);
int	 wcn_wmi_peer_param(struct wcn *, const uint8_t *, int id, uint32_t);
int	 wcn_wmi_powersave(struct wcn *, int on);
int	 wcn_wmi_key(struct wcn *, const uint8_t *mac, int idx, int group,
	    int cipher, const uint8_t *key, int len, int miclen);
int	 wcn_wmi_mgmt(struct wcn *, int id, size_t len);
int	 wcn_wmi_wmm(struct wcn *, const struct ieee80211_edca_ac_params *);
struct wcn_assoc {
	uint32_t	aid, flags, caps, lintval, htcaps, max_mpdu, density,
			rate_caps, nss, vhtcaps, mode;
	uint8_t		rates[16], mcs[16];
	int		nrates, nmcs;
	uint32_t	vht_rx_rate, vht_rx_mcs, vht_tx_rate, vht_tx_mcs;
};
int	 wcn_wmi_assoc(struct wcn *, const uint8_t *, const struct wcn_assoc *);

#define WCN_MODE_11A		0
#define WCN_MODE_11G		1
#define WCN_MODE_11B		2
#define WCN_MODE_11NA_HT20	4
#define WCN_MODE_11NG_HT20	5
#define WCN_MODE_11NA_HT40	6
#define WCN_MODE_11NG_HT40	7
#define WCN_MODE_11AC_VHT20	8
#define WCN_MODE_11AC_VHT40	9
#define WCN_MODE_11AC_VHT80	10
#define WCN_CHAN_HT40_PLUS	0x40
#define WCN_CHAN_PASSIVE	0x80
#define WCN_CHAN_DFS		0x400
#define WCN_CHAN_HT		0x800
#define WCN_CHAN_VHT		0x1000

/* a received management frame's channel and signal ride in ph_cookie */
#define WCN_RX_COOKIE(chan, snr, dec) \
	((void *)(uintptr_t)((chan) & 0xff | ((snr) & 0xff) << 8 | (dec) << 16))
#define WCN_RX_CHAN(c)		((uintptr_t)(c) & 0xff)
#define WCN_RX_SNR(c)		((uintptr_t)(c) >> 8 & 0xff)
#define WCN_RX_DEC(c)		((uintptr_t)(c) >> 16 & 1)
#endif
