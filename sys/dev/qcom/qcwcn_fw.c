/*
 * WCN3990 Wi-Fi: messages to and from the firmware.  MIT license, see LICENSE.
 *
 * WMI carries commands and events, each a number and a list of tagged,
 * length-prefixed structures ("TLV").  HTT carries data frames: to send one,
 * a descriptor pointing at it; received ones land in buffers we have put on
 * a ring, and a message tells which.  Numbers and layouts as in Linux's
 * ath10k driver (ISC license).
 */
#include <sys/net_compat.h>
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/mbuf.h>
#include <sys/mutex.h>
#include <sys/socket.h>
#include <net/if.h>
#include <net/if_var.h>
#include <net/if_media.h>
#include <netinet/in.h>
#include <netinet/if_ether.h>
#include <net80211/ieee80211_var.h>
#include <machine/cpufunc.h>
#include <machine/pmap.h>
#include <dev/qcom/qcwcn.h>
#include <uvm/uvm_page.h>

/* --- building commands --- */

enum {
	CMD_INIT = 1, CMD_SCAN_START = 0x3001, CMD_SCAN_STOP, CMD_CHAN_LIST,
	CMD_PDEV_PARAM = 0x4003,
	CMD_VDEV_CREATE = 0x5001, CMD_VDEV_DELETE, CMD_VDEV_START,
	CMD_VDEV_RESTART, CMD_VDEV_UP, CMD_VDEV_STOP, CMD_VDEV_DOWN,
	CMD_VDEV_PARAM, CMD_VDEV_KEY, CMD_VDEV_WMM = 0x500d,
	CMD_PEER_CREATE = 0x6001, CMD_PEER_DELETE, CMD_PEER_FLUSH,
	CMD_PEER_PARAM, CMD_PEER_ASSOC,
	CMD_MGMT_TX = 0x7008, CMD_STA_PS = 0x9001, CMD_HANG = 0x1d008,

	EV_SERVICE_READY = 1, EV_READY, EV_SERVICE_AVAILABLE,
	EV_SCAN = 0x3001, EV_VDEV_START = 0x5001, EV_VDEV_STOPPED,
	EV_KEY_DONE, EV_PEER_KICKOUT = 0x6001, EV_PEER_DELETED = 0x6007,
	EV_MGMT_RX = 0x7001, EV_MGMT_TX_DONE = 0x7006, EV_ROAM = 0xb001,
};

enum {
	T_UINT32S = 0x10, T_BYTES, T_STRUCTS, T_FIXED_STRUCTS,
	T_SERVICE_READY = 0x20, T_HAL_REG_CAP, T_MEM_REQ, T_READY,
	T_SCAN_EVENT, T_VDEV_START_RESP = 0x28, T_MGMT_RX = 0x2c,
	T_INIT = 0x4a, T_RESOURCES, T_MEM_CHUNK, T_SCAN_START, T_SCAN_STOP,
	T_CHAN_LIST, T_CHANNEL, T_PDEV_PARAM = 0x52, T_VDEV_CREATE = 0x56,
	T_VDEV_DELETE, T_VDEV_START, T_VDEV_UP = 0x5c, T_VDEV_STOP,
	T_VDEV_DOWN, T_VDEV_PARAM, T_VDEV_KEY, T_PEER_CREATE, T_PEER_DELETE,
	T_PEER_FLUSH, T_PEER_PARAM, T_PEER_ASSOC, T_VHT_RATES, T_STA_PS = 0x6c,
	T_HANG = 0x98, T_VDEV_WMM = 0xc7, T_MGMT_TX = 0x1a6,
	T_MGMT_TX_DONE = 0x1a7,
};

struct cmd {
	uint32_t	b[(WCN_CE_BUF - 8) / 4];
	size_t		n;			/* words */
};

/* only the driver works on it, under its lock */
static struct cmd C;

static void
begin(uint32_t id)
{
	memset(&C, 0, sizeof(C));
	C.b[0] = id;
	C.n = 1;
}

/* the next structure, zeroed; what it holds may nest */
static uint32_t *
tlv(int tag, size_t len)
{
	uint32_t *p = &C.b[C.n];

	KASSERT((C.n + 1) * 4 + len <= sizeof(C.b));
	p[0] = (uint32_t)tag << 16 | (uint32_t)roundup(len, 4);
	C.n += 1 + (tag == T_STRUCTS ? 0 : howmany(len, 4));
	return p + 1;
}

static int
send(struct wcn *sc)
{
	int error = wcn_htc_send(sc, EP_WMI, C.b, C.n * 4);

	if (error && !sc->dead)
		printf("wcn: command %#x: error %d\n", C.b[0], error);
	return error;
}

/* the commands that are one structure of a few numbers */
static int
simple(struct wcn *sc, uint32_t id, int tag, const uint32_t *v, int n)
{
	begin(id);
	memcpy(tlv(tag, n * 4), v, n * 4);
	return send(sc);
}
#define SIMPLE(sc, id, tag, ...) \
	simple(sc, id, tag, (const uint32_t []){ __VA_ARGS__ }, \
	    nitems(((const uint32_t []){ __VA_ARGS__ })))

/* a MAC address as two words */
#define MAC1(m)	((uint32_t)(m)[0] | (uint32_t)(m)[1] << 8 | \
		    (uint32_t)(m)[2] << 16 | (uint32_t)(m)[3] << 24)
#define MAC2(m)	((uint32_t)(m)[4] | (uint32_t)(m)[5] << 8)

static void
put_chan(uint32_t *p, const struct wcn_chan *c)
{
	p[0] = c->freq;
	p[1] = c->center;
	p[3] = c->flags | c->mode;
	/* half dBm: least, most, allowed; and most again after the antenna */
	p[4] = (uint32_t)c->power * 2 << 8 | (uint32_t)c->power * 2 << 16;
	p[5] = (uint32_t)c->power * 2 << 8;
}

int
wcn_wmi_chan_list(struct wcn *sc, const struct wcn_chan *c, int n)
{
	begin(CMD_CHAN_LIST);
	tlv(T_CHAN_LIST, 4)[0] = n;
	tlv(T_STRUCTS, n * 28);
	for (int i = 0; i < n; i++)
		put_chan(tlv(T_CHANNEL, 24), &c[i]);
	return send(sc);
}

int
wcn_wmi_scan(struct wcn *sc, const uint16_t *freqs, int n,
    const uint8_t *ssid, int ssid_len)
{
	uint32_t *p;

	begin(CMD_SCAN_START);
	p = tlv(T_SCAN_START, 100);
	p[0] = 0xa001;			/* scan, requester */
	p[1] = 0xa001;
	p[3] = 1;			/* priority: low */
	p[4] = 1 | 2 | 0x10;		/* tell of start, end, not run */
	p[5] = 60;			/* ms per active channel */
	p[6] = 120;			/* per passive one */
	p[7] = 50;			/* at home between channels */
	p[8] = 500;
	p[12] = 20000;			/* at most */
	p[13] = 5;			/* ms before the first probe */
	p[14] = 2 | 4 | 8 | 0x20;	/* broadcast probes, all rates */
	p[16] = n;
	p[17] = 1;
	p[18] = ssid_len ? 2 : 1;
	p[20] = 3;			/* probes */
	p = tlv(T_UINT32S, n * 4);
	for (int i = 0; i < n; i++)
		p[i] = freqs[i];
	p = tlv(T_FIXED_STRUCTS, (ssid_len ? 2 : 1) * 36);
	if (ssid_len) {
		p[9] = ssid_len;
		memcpy(&p[10], ssid, ssid_len);
	}
	p = tlv(T_FIXED_STRUCTS, 8);
	p[0] = 0xffffffff;
	p[1] = 0xffff;
	tlv(T_BYTES, 0);
	return send(sc);
}

int
wcn_wmi_scan_stop(struct wcn *sc)
{
	return SIMPLE(sc, CMD_SCAN_STOP, T_SCAN_STOP, 0xa001, 0xa001, 0, 0);
}

int
wcn_wmi_vdev_create(struct wcn *sc)
{
	return SIMPLE(sc, CMD_VDEV_CREATE, T_VDEV_CREATE, 0, 2 /* station */, 0,
	    MAC1(sc->mac), MAC2(sc->mac));
}

int
wcn_wmi_vdev_start(struct wcn *sc, const struct wcn_chan *c, int bintval,
    int dtim)
{
	int error;
	uint32_t *p;

	begin(CMD_VDEV_START);
	p = tlv(T_VDEV_START, 72);
	p[2] = bintval;
	p[3] = dtim;
	put_chan(tlv(T_CHANNEL, 24), c);
	tlv(T_STRUCTS, 0);
	sc->vdev_started = 0;
	if ((error = send(sc)) != 0)
		return error;
	if (wcn_wait(sc, &sc->vdev_started, 3000)) {
		printf("wcn: no answer about channel %u\n", c->freq);
		return ETIMEDOUT;
	}
	return sc->vdev_status ? EINVAL : 0;
}

int
wcn_wmi_vdev_stop(struct wcn *sc)
{
	int error;

	sc->vdev_stopped = 0;
	if ((error = SIMPLE(sc, CMD_VDEV_STOP, T_VDEV_STOP, 0)) != 0)
		return error;
	return wcn_wait(sc, &sc->vdev_stopped, 3000);
}

int
wcn_wmi_vdev_up(struct wcn *sc, int aid, const uint8_t *bssid)
{
	return SIMPLE(sc, CMD_VDEV_UP, T_VDEV_UP, 0, aid, MAC1(bssid),
	    MAC2(bssid));
}

int
wcn_wmi_vdev_down(struct wcn *sc)
{
	return SIMPLE(sc, CMD_VDEV_DOWN, T_VDEV_DOWN, 0);
}

int
wcn_wmi_vdev_param(struct wcn *sc, int id, uint32_t v)
{
	return SIMPLE(sc, CMD_VDEV_PARAM, T_VDEV_PARAM, 0, id, v);
}

int
wcn_wmi_pdev_param(struct wcn *sc, int id, uint32_t v)
{
	return SIMPLE(sc, CMD_PDEV_PARAM, T_PDEV_PARAM, 0, id, v);
}

int
wcn_wmi_peer_create(struct wcn *sc, const uint8_t *m)
{
	int error;

	sc->peer_mapped = 0;
	if ((error = SIMPLE(sc, CMD_PEER_CREATE, T_PEER_CREATE, 0, MAC1(m),
	    MAC2(m), 0)) != 0)
		return error;
	return wcn_wait(sc, &sc->peer_mapped, 3000);
}

int
wcn_wmi_peer_delete(struct wcn *sc, const uint8_t *m)
{
	/* frames still queued for it go first */
	SIMPLE(sc, CMD_PEER_FLUSH, T_PEER_FLUSH, 0, MAC1(m), MAC2(m),
	    0xffffffff);
	sc->peer_deleted = 0;
	if (SIMPLE(sc, CMD_PEER_DELETE, T_PEER_DELETE, 0, MAC1(m), MAC2(m)))
		return EIO;
	return wcn_wait(sc, &sc->peer_deleted, 2000);
}

int
wcn_wmi_peer_param(struct wcn *sc, const uint8_t *m, int id, uint32_t v)
{
	return SIMPLE(sc, CMD_PEER_PARAM, T_PEER_PARAM, 0, MAC1(m), MAC2(m),
	    id, v);
}

int
wcn_wmi_powersave(struct wcn *sc, int on)
{
	return SIMPLE(sc, CMD_STA_PS, T_STA_PS, 0, on);
}

int
wcn_wmi_key(struct wcn *sc, const uint8_t *mac, int idx, int group, int cipher,
    const uint8_t *key, int len, int miclen)
{
	uint32_t *p;
	int error;

	begin(CMD_VDEV_KEY);
	p = tlv(T_VDEV_KEY, 92);
	p[1] = MAC1(mac);
	p[2] = MAC2(mac);
	p[3] = idx;
	p[4] = group;
	p[5] = cipher;
	p[20] = len;
	p[21] = miclen;
	p[22] = miclen;
	p = tlv(T_BYTES, len);
	if (len)
		memcpy(p, key, len);
	sc->key_done = 0;
	error = send(sc);
	explicit_bzero(&C, sizeof(C));
	return error ? error : wcn_wait(sc, &sc->key_done, 3000);
}

/* the frame is in mgtbuf's buffer id */
int
wcn_wmi_mgmt(struct wcn *sc, int id, size_t len)
{
	size_t part = roundup(MIN(len, 64), 4);
	paddr_t pa = sc->mgtbuf.pa + id * WCN_TX_BUF;
	uint32_t *p;

	begin(CMD_MGMT_TX);
	p = tlv(T_MGMT_TX, 28);
	p[1] = id;
	p[3] = (uint32_t)pa;
	p[4] = (uint32_t)(pa >> 32);
	p[5] = len;
	p[6] = part;
	memcpy(tlv(T_BYTES, part), sc->mgtbuf.va + id * WCN_TX_BUF, part);
	return send(sc);
}

/* best effort, background, video, voice: the order both sides use */
int
wcn_wmi_wmm(struct wcn *sc, const struct ieee80211_edca_ac_params *ac)
{
	uint32_t *p;

	begin(CMD_VDEV_WMM);
	p = tlv(T_VDEV_WMM, 4 + 4 * 28);
	for (int i = 0; i < 4; i++) {
		p[1 + i * 7 + 1] = (1U << ac[i].ac_ecwmin) - 1;
		p[1 + i * 7 + 2] = (1U << ac[i].ac_ecwmax) - 1;
		p[1 + i * 7 + 3] = ac[i].ac_aifsn;
		p[1 + i * 7 + 4] = ac[i].ac_txoplimit;
		p[1 + i * 7 + 5] = ac[i].ac_acm;
	}
	return send(sc);
}

int
wcn_wmi_assoc(struct wcn *sc, const uint8_t *mac, const struct wcn_assoc *a)
{
	uint32_t *p;

	begin(CMD_PEER_ASSOC);
	p = tlv(T_PEER_ASSOC, 76);
	p[0] = MAC1(mac);
	p[1] = MAC2(mac);
	p[3] = 1;			/* new */
	p[4] = a->aid;
	p[5] = a->flags;
	p[6] = a->caps;
	p[7] = a->lintval;
	p[8] = a->htcaps;
	p[9] = a->max_mpdu;
	p[10] = a->density;
	p[11] = a->rate_caps;
	p[12] = a->nss;
	p[13] = a->vhtcaps;
	p[14] = a->mode;
	p[17] = a->nrates;
	p[18] = a->nmcs;
	memcpy(tlv(T_BYTES, a->nrates), a->rates, a->nrates);
	memcpy(tlv(T_BYTES, a->nmcs), a->mcs, a->nmcs);
	p = tlv(T_VHT_RATES, 16);
	p[0] = a->vht_rx_rate;
	p[1] = a->vht_rx_mcs;
	p[2] = a->vht_tx_rate;
	p[3] = a->vht_tx_mcs;
	return send(sc);
}

/* --- events --- */

/* the first structure with this tag, at least min bytes; or NULL */
static const uint32_t *
find(const uint8_t *p, size_t len, int tag, size_t min, size_t *lenp)
{
	while (len >= 4) {
		size_t l = p[0] | (size_t)p[1] << 8;
		int t = p[2] | p[3] << 8;

		if (l > len - 4)
			break;
		if (t == tag && l >= min) {
			if (lenp)
				*lenp = l;
			return (const uint32_t *)(p + 4);
		}
		p += 4 + l;
		len -= 4 + l;
	}
	return NULL;
}

static void
mac_from(uint8_t *m, const uint32_t *p)
{
	for (int i = 0; i < ETHER_ADDR_LEN; i++)
		m[i] = (uint8_t)(p[i / 4] >> i % 4 * 8);
}

static void
service_ready(struct wcn *sc, const uint8_t *p, size_t len)
{
	const uint32_t *v;
	size_t l;

	if ((v = find(p, len, T_SERVICE_READY, 72, NULL)) == NULL)
		return;
	sc->ht_cap = v[10];
	sc->vht_cap = v[11];
	sc->vht_mcs = v[12];
	if ((v = find(p, len, T_UINT32S, 4, &l)) != NULL)
		memcpy(sc->services, v, MIN(l, sizeof(sc->services)));
	/* it wants some of our memory: a list of structures, each tagged */
	for (const uint8_t *q = p; (size_t)(q - p) + 4 <= len; ) {
		size_t n = q[0] | (size_t)q[1] << 8;
		int t = q[2] | q[3] << 8;

		if (n > len - (q - p) - 4)
			break;
		if (t == T_MEM_REQ && n >= 16 && sc->nmemreq < 8)
			memcpy(sc->memreq[sc->nmemreq++], q + 4, 16);
		q += 4 + (t == T_STRUCTS ? 0 : n);
	}
	sc->service_ready = 1;
}

static void
mgmt_rx(struct wcn *sc, const uint8_t *p, size_t len)
{
	const uint32_t *v = find(p, len, T_MGMT_RX, 24, NULL);
	const struct ieee80211_frame *wh;
	const uint8_t *f;
	struct mbuf *m;
	size_t l;

	f = (const uint8_t *)find(p, len, T_BYTES, sizeof(*wh), &l);
	/* status: 1 bad checksum, 2 decryption, 4 MIC, 32 no key */
	if (v == NULL || f == NULL || v[4] > l || v[4] < sizeof(*wh) ||
	    v[5] & (1 | 8 | 0x10 | 0x20))
		return;
	wh = (const struct ieee80211_frame *)f;
	if ((wh->i_fc[0] & IEEE80211_FC0_TYPE_MASK) != IEEE80211_FC0_TYPE_MGT)
		return;
	/* the firmware looks after block acknowledgement itself */
	if ((wh->i_fc[0] & IEEE80211_FC0_SUBTYPE_MASK) ==
	    IEEE80211_FC0_SUBTYPE_ACTION && v[4] > sizeof(*wh) &&
	    f[sizeof(*wh)] == IEEE80211_CATEG_BA)
		return;
	if (ml_len(&sc->rx_list) > WCN_NRX ||
	    (m = m_devget((char *)(uintptr_t)f, v[4], 0)) == NULL)
		return;
	m->m_pkthdr.ph_cookie = WCN_RX_COOKIE(v[0], v[1], 0);
	ml_enqueue(&sc->rx_list, m);
}

/* may run while the driver waits for something: just note things here */
void
wcn_wmi_input(struct wcn *sc, const uint8_t *p, size_t len)
{
	uint32_t id;
	const uint32_t *v;

	if (len < 4)
		return;
	memcpy(&id, p, 4);
	id &= 0xffffff;
	p += 4;
	len -= 4;
	/* most events are one structure; its words */
	v = len >= 4 ? (const uint32_t *)(p + 4) : NULL;

	switch (id) {
	case EV_SERVICE_READY:
		service_ready(sc, p, len);
		break;
	case EV_READY:
		if ((v = find(p, len, T_READY, 32, NULL)) == NULL)
			break;
		if (ETHER_IS_ANYADDR(sc->mac))
			mac_from(sc->mac, v + 6);
		sc->ready = 1;
		break;
	case EV_SCAN:
		if ((v = find(p, len, T_SCAN_EVENT, 24, NULL)) == NULL)
			break;
		if (v[0] == 2 || v[0] == 0x10 || v[0] == 0x40)
			sc->scan_done = 1;	/* or not run at all */
		break;
	case EV_VDEV_START:
		if ((v = find(p, len, T_VDEV_START_RESP, 16, NULL)) == NULL)
			break;
		sc->vdev_status = v[3];
		if (v[3])
			printf("wcn: channel refused: %u\n", v[3]);
		sc->vdev_started = 1;
		break;
	case EV_VDEV_STOPPED:
		sc->vdev_stopped = 1;
		break;
	case EV_KEY_DONE:
		sc->key_done = 1;
		break;
	case EV_PEER_DELETED:
		sc->peer_deleted = 1;
		break;
	case EV_PEER_KICKOUT:
		sc->kicked = 1;
		break;
	case EV_ROAM:
		if (len >= 12 && v[1] == 2)
			sc->beacon_lost = 1;
		break;
	case EV_MGMT_RX:
		mgmt_rx(sc, p, len);
		break;
	case EV_MGMT_TX_DONE:
		if ((v = find(p, len, T_MGMT_TX_DONE, 8, NULL)) != NULL &&
		    v[0] < WCN_NMGT)
			sc->mgt_busy &= ~(1U << v[0]);
		break;
	}
}

/* --- HTT --- */

enum { H2T_VERSION, H2T_TX, H2T_RX_RING, H2T_AGGR = 5, H2T_FRAG_BANK };
enum { T2H_VERSION, T2H_PEER_MAP = 3, T2H_PEER_UNMAP, T2H_TX_DONE = 7,
    T2H_RX_IN_ORDER = 0x12 };

/* the descriptor in front of a received frame, in bytes */
#define RXD_ATTENTION	4
#define RXD_FRAG_INFO	8
#define RXD_MPDU_START	16
#define RXD_MSDU_START	28
#define RXD_MSDU_END	48
#define RXD_MPDU_END	104
#define RXD_PPDU_START	108
#define RXD_PPDU_END	148
#define RXD_HDR		296
#define RXD_SIZE	360
#define ATT_BAD		(1U << 30 | 1U << 29 | 1U << 28 | 1U << 27)
#define MPDU_NO_CIPHER	7

#define TXHDR_SIZE	64	/* HTC, HTT command; 28 used */
#define TXEXT_SIZE	72

static uint32_t
le16(const uint8_t *p)
{
	return p[0] | (uint32_t)p[1] << 8;
}

static void
put16(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
}

static void
put64(uint8_t *p, uint64_t v)
{
	for (int i = 0; i < 8; i++)
		p[i] = (uint8_t)(v >> i * 8);
}

static void
rx_fill(struct wcn *sc, uint32_t buf)
{
	paddr_t pa = sc->rx_pa + buf * WCN_RX_BUF;

	*(volatile uint32_t *)(PHYS_TO_DMAP(pa) + RXD_ATTENTION) = 0;
	dcache_wbinv_poc(PHYS_TO_DMAP(pa), WCN_RX_BUF);
	sc->rx_ring[sc->rx_wr] = pa;
	sc->rx_wr = (sc->rx_wr + 1) & (WCN_NRX - 1);
}

/* one received frame, len bytes behind its descriptor */
static void
rx_frame(struct wcn *sc, const uint8_t *b, size_t len)
{
	const uint32_t *d = (const uint32_t *)b;
	uint32_t end0 = d[(RXD_MSDU_END + 16) / 4];
	uint32_t pad = d[(RXD_MSDU_END + 32) / 4] >> 10 & 7;
	struct ieee80211_frame *wh;
	struct mbuf *m;

	if (end0 & 1U << 14)		/* the first in its packet */
		sc->rx_hwdec = d[RXD_MPDU_START / 4] >> 28 != MPDU_NO_CIPHER;
	if (d[RXD_ATTENTION / 4] & ATT_BAD || len < sizeof(*wh) + 8 ||
	    RXD_SIZE + pad + len > WCN_RX_BUF ||
	    ml_len(&sc->rx_list) > WCN_NRX) {
		sc->rx_bad++;
		return;
	}
	b += RXD_SIZE + pad;
	if ((b[0] & IEEE80211_FC0_TYPE_MASK) != IEEE80211_FC0_TYPE_DATA)
		return;
	if ((m = m_devget((char *)(uintptr_t)b, len, 0)) == NULL)
		return;
	/*
	 * Decrypted, checked for replays and duplicates, and taken out of
	 * its aggregate: a plain data frame is left.
	 */
	wh = mtod(m, struct ieee80211_frame *);
	wh->i_fc[0] &= ~IEEE80211_FC0_SUBTYPE_QOS;
	wh->i_fc[1] &= ~(IEEE80211_FC1_RETRY | IEEE80211_FC1_PROTECTED |
	    IEEE80211_FC1_ORDER | IEEE80211_FC1_MORE_FRAG);
	m->m_pkthdr.ph_cookie = WCN_RX_COOKIE(0, 0, sc->rx_hwdec);
	ml_enqueue(&sc->rx_list, m);
}

static void
rx_in_order(struct wcn *sc, const uint8_t *p, size_t len)
{
	uint32_t n;

	/* flags, peer (2), interface, 1 unused, count (2) */
	if (len < 8)
		return;
	n = le16(p + 6);
	if (len < 8 + n * 12)
		return;
	for (uint32_t i = 0; i < n; i++) {
		const uint8_t *q = p + 8 + i * 12;
		paddr_t pa = 0;
		uint32_t buf;

		for (int k = 0; k < 8; k++)
			pa |= (paddr_t)q[k] << k * 8;
		buf = (uint32_t)((pa - sc->rx_pa) / WCN_RX_BUF);
		if (pa < sc->rx_pa || (pa - sc->rx_pa) % WCN_RX_BUF ||
		    buf >= WCN_NRX / 2 - 1) {
			printf("wcn: strange receive buffer %#lx\n", pa);
			continue;
		}
		dcache_inv_poc(PHYS_TO_DMAP(pa), WCN_RX_BUF);
		/* offloaded frames and fragments are not ours to handle */
		if (!(p[1] & 0x60))
			rx_frame(sc, (const uint8_t *)PHYS_TO_DMAP(pa),
			    le16(q + 8));
		else
			sc->rx_odd++;
		rx_fill(sc, buf);
	}
	dsb_sy();
	*sc->rx_alloc = sc->rx_wr;
	dsb_sy();
}

void
wcn_htt_input(struct wcn *sc, const uint8_t *p, size_t len)
{
	uint32_t id;

	if (len < 4)
		return;
	switch (p[0]) {
	case T2H_VERSION:
		printf("wcn: HTT version %d.%d\n", p[2], p[1]);
		sc->htt_ready = 1;
		break;
	case T2H_PEER_MAP:
		sc->peer_mapped = 1;
		break;
	case T2H_PEER_UNMAP:
		sc->peer_deleted = 1;
		break;
	case T2H_TX_DONE:
		sc->tx_stat[p[1] & 7] += p[2];
		for (uint32_t i = 0; i < p[2] && 4 + i * 2 + 2 <= len; i++) {
			id = le16(p + 4 + i * 2);
			if (id < WCN_NTX && sc->tx_nfree < WCN_NTX)
				sc->tx_free[sc->tx_nfree++] = (uint16_t)id;
		}
		break;
	case T2H_RX_IN_ORDER:
		rx_in_order(sc, p, len);
		break;
	}
}

/* let the firmware crash, to see that we get over it */
int
wcn_wmi_hang(struct wcn *sc)
{
	return SIMPLE(sc, CMD_HANG, T_HANG, 1 /* assertion */, 0 /* ms */);
}

static int
dma(struct wcn_mem *m, size_t len)
{
	return m->va == NULL && (m->va = wcn_dma_alloc(len, &m->pa)) == NULL ? ENOMEM : 0;
}

#define NDESC	1056		/* frames the firmware may think we send */

static int
htt_start(struct wcn *sc)
{
	uint8_t b[64] = { H2T_VERSION };
	paddr_t pa;
	uint32_t *p;
	int error, order = 0;

	/* a second start uses the memory of the first */
	if (dma(&sc->txhdr, WCN_NTX * TXHDR_SIZE) ||
	    dma(&sc->txext, NDESC * TXEXT_SIZE) ||
	    dma(&sc->txbuf, WCN_NTX * WCN_TX_BUF) ||
	    dma(&sc->mgtbuf, WCN_NMGT * WCN_TX_BUF))
		return ENOMEM;
	if (sc->rx_ring == NULL &&
	    (sc->rx_ring = wcn_dma_alloc(WCN_NRX * 8, &sc->rx_ring_pa)) == NULL)
		return ENOMEM;
	if (sc->rx_alloc == NULL) {
		if ((p = wcn_dma_alloc(PAGE_SIZE, &sc->rx_alloc_pa)) == NULL)
			return ENOMEM;
		sc->rx_alloc = p;
	}
	while ((PAGE_SIZE << order) < WCN_NRX / 2 * WCN_RX_BUF)
		order++;
	if (sc->rx_pa == 0 &&
	    (sc->rx_pa = uvm_pages_alloc(order, UVM_ZERO)) == 0)
		return ENOMEM;
	sc->rx_wr = 0;
	sc->tx_nfree = 0;
	for (int i = 0; i < WCN_NTX; i++)
		sc->tx_free[sc->tx_nfree++] = (uint16_t)i;

	if ((error = wcn_htc_send(sc, EP_HTT, b, 4)) != 0)
		return error;
	if (wcn_wait(sc, &sc->htt_ready, 3000)) {
		printf("wcn: no answer from HTT\n");
		return ETIMEDOUT;
	}

	/* where the descriptors with the addresses of frames to send are */
	memset(b, 0, sizeof(b));
	b[0] = H2T_FRAG_BANK;
	b[2] = 1;
	b[3] = TXEXT_SIZE;
	put64(b + 4, sc->txext.pa);
	put16(b + 4 + 32 + 2, NDESC - 1);
	if ((error = wcn_htc_send(sc, EP_HTT, b, 64)) != 0)
		return error;

	/*
	 * The receive ring.  Never more than half full: the firmware
	 * compares indices modulo the size.
	 */
	for (uint32_t i = 0; i < WCN_NRX / 2 - 1; i++)
		rx_fill(sc, i);
	*sc->rx_alloc = sc->rx_wr;
	dsb_sy();
	pa = sc->rx_ring_pa;
	memset(b, 0, sizeof(b));
	b[0] = H2T_RX_RING;
	b[1] = 1;			/* rings */
	put64(b + 4, sc->rx_alloc_pa);
	put64(b + 12, pa);
	put16(b + 20, WCN_NRX);
	put16(b + 22, WCN_RX_BUF);
	put16(b + 24, 0xffff);		/* everything, all kinds of frames */
	put16(b + 26, sc->rx_wr);
	put16(b + 28, RXD_HDR / 4);
	put16(b + 30, RXD_SIZE / 4);
	put16(b + 32, RXD_PPDU_START / 4);
	put16(b + 34, RXD_PPDU_END / 4);
	put16(b + 36, RXD_MPDU_START / 4);
	put16(b + 38, RXD_MPDU_END / 4);
	put16(b + 40, RXD_MSDU_START / 4);
	put16(b + 42, RXD_MSDU_END / 4);
	put16(b + 44, RXD_ATTENTION / 4);
	put16(b + 46, RXD_FRAG_INFO / 4);
	if ((error = wcn_htc_send(sc, EP_HTT, b, 48)) != 0)
		return error;

	b[0] = H2T_AGGR;
	b[1] = 64;			/* frames in one go */
	b[2] = 3;
	b[3] = 0;
	return wcn_htc_send(sc, EP_HTT, b, 4);
}

static int
wmi_init(struct wcn *sc)
{
	uint32_t *p, chunk[8][4], n = 0;

	for (uint32_t i = 0; i < sc->nmemreq; i++) {
		uint32_t *r = sc->memreq[i], units = r[3];
		size_t size;
		paddr_t pa;

		if (r[2] & 2)
			units = 33 + 1;		/* one per peer */
		else if (r[2] & 1)
			units = 4 + 1;		/* per interface */
		size = (size_t)units * roundup(r[1], 4);
		if (size == 0)
			continue;
		/* the same firmware wants the same again */
		pa = sc->fwmem[n].pa;
		if (size > 16 << 20 || (sc->fwmem[n].size < size &&
		    wcn_dma_alloc(size, &pa) == NULL)) {
			printf("wcn: no %zu bytes for the firmware\n", size);
			return ENOMEM;
		}
		sc->fwmem[n].pa = pa;
		sc->fwmem[n].size = MAX(size, sc->fwmem[n].size);
		chunk[n][0] = r[0];
		chunk[n][1] = (uint32_t)pa;
		chunk[n][2] = size;
		chunk[n++][3] = (uint32_t)(pa >> 32);
	}

	begin(CMD_INIT);
	p = tlv(T_INIT, 28);
	p[0] = 0x01000000;		/* interface version, "QCA_ML" */
	p[1] = 53;
	p[2] = 0x5f414351;
	p[3] = 0x4c4d;
	p[6] = n;
	p = tlv(T_RESOURCES, 176);
	p[0] = 4;			/* interfaces */
	p[1] = 33;			/* peers */
	if (sc->services[0x41 / 32] & 1U << 0x41 % 32)
		p[2] = p[3] = 4;	/* reordering done for us */
	p[4] = 2;			/* keys per peer */
	p[5] = 66;			/* traffic ids */
	p[6] = 16;
	p[7] = p[8] = 7;		/* antennas */
	p[9] = p[10] = p[11] = 100;	/* reorder timeouts, ms */
	p[12] = 40;
	p[13] = 1;			/* received frames: "native Wi-Fi" */
	p[14] = 4;
	p[15] = p[16] = 4;
	p[17] = 8;
	p[21] = 0x400;
	p[22] = 2;
	p[27] = 2;
	p[28] = NDESC;
	p[29] = 2;
	p[30] = 1;
	p[31] = 0x20;
	p[32] = 2;
	p[33] = 5;
	p[34] = 22;
	p[35] = 6;
	p[37] = p[38] = 1;
	tlv(T_STRUCTS, n * 20);
	for (uint32_t i = 0; i < n; i++)
		memcpy(tlv(T_MEM_CHUNK, 16), chunk[i], 16);
	return send(sc);
}

/* from the copy engines being up to an interface that can scan */
int
wcn_fw_start(struct wcn *sc)
{
	int error;

	if (wcn_wait(sc, &sc->service_ready, 5000)) {
		printf("wcn: no list of services\n");
		return ETIMEDOUT;
	}
	if ((error = wmi_init(sc)) != 0)
		return error;
	if (wcn_wait(sc, &sc->ready, 5000)) {
		printf("wcn: firmware not ready after init\n");
		return ETIMEDOUT;
	}
	if (ETHER_IS_ANYADDR(sc->mac) || ETHER_IS_MULTICAST(sc->mac)) {
		arc4random_buf(sc->mac, sizeof(sc->mac));
		sc->mac[0] = (sc->mac[0] & 0xfc) | 2;	/* made up here */
	}
	if ((error = htt_start(sc)) != 0)
		return error;
	wcn_wmi_pdev_param(sc, 0x22, 1);	/* QoS for protected mgmt */
	wcn_wmi_pdev_param(sc, 0x0a, 1);	/* dynamic bandwidth */
	wcn_wmi_pdev_param(sc, 0x23, 0);	/* ARP: best effort */
	wcn_wmi_pdev_param(sc, 0x25, 1);	/* noise immunity */
	wcn_wmi_pdev_param(sc, 1, 1);		/* one antenna */
	wcn_wmi_pdev_param(sc, 2, 1);
	if ((error = wcn_wmi_vdev_create(sc)) != 0)
		return error;
	wcn_wmi_vdev_param(sc, 0x22, 1);	/* streams */
	wcn_wmi_vdev_param(sc, 0x30, 1);	/* frames to send: native */
	return 0;
}
