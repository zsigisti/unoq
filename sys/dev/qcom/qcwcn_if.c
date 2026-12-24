/*
 * WCN3990 Wi-Fi: the network interface.  MIT license, see LICENSE.
 *
 * net80211 decides which network to join and speaks the protocol; the
 * firmware scans, encrypts, aggregates and picks rates.  A thread does all
 * the work.  It holds the interface's if_drvlock while it does, which the
 * network stack also holds around the calls below.
 */
#include <sys/net_compat.h>
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/kernel.h>
#include <sys/malloc.h>
#include <sys/mbuf.h>
#include <sys/mutex.h>
#include <sys/proc.h>
#include <sys/socket.h>
#include <sys/sockio.h>
#include <sys/srwlock.h>
#include <net/bpf.h>
#include <net/if.h>
#include <net/if_var.h>
#include <net/if_media.h>
#include <netinet/in.h>
#include <netinet/if_ether.h>
#include <net80211/ieee80211_var.h>
#include <machine/cpufunc.h>
#include <dev/qcom/qcwcn.h>

int	wcn_start(const uint8_t *);
void	wcn_stop(int);
int	wcn_crash(void);
int	wcn_stuck(void);

#define NOISE_FLOOR	(-95)
#define TX_ROOM		(WCN_TX_BUF - 64)
#define TID_NONE	16

static struct wcn wcn;
static int wcn_started;		/* its thread is there */

static const uint8_t chan2[] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13 };
static const uint8_t chan5[] = {
	36, 40, 44, 48, 52, 56, 60, 64, 100, 104, 108, 112, 116, 120, 124, 128,
	132, 136, 140, 149, 153, 157, 161, 165
};

/* --- sending --- */

static int
tx_mgmt(struct wcn *sc, struct mbuf *m)
{
	size_t len = m->m_pkthdr.len;
	int id;

	for (id = 0; id < WCN_NMGT && sc->mgt_busy & (1U << id); id++)
		;
	if (id == WCN_NMGT)
		return ENOBUFS;
	if (len > TX_ROOM || !sc->have_peer)
		return EINVAL;
	m_copydata(m, 0, len, sc->mgtbuf.va + id * WCN_TX_BUF);
	dsb_sy();
	sc->mgt_busy |= 1U << id;
	if (wcn_wmi_mgmt(sc, id, len) != 0) {
		sc->mgt_busy &= ~(1U << id);
		return EIO;
	}
	return 0;
}

/*
 * A data frame, with its 802.11 header.  tid is its class of traffic, or
 * TID_NONE: those go out one by one at the lowest rate.
 */
static int
tx_data(struct wcn *sc, struct mbuf *m, uint32_t tid)
{
	struct ieee80211_frame wh;
	size_t hlen = sizeof(wh), len = m->m_pkthdr.len, rest;
	uint8_t *b, *h, *e;
	paddr_t pa;
	uint32_t id, flags1, part;
	int error;

	m_copydata(m, 0, sizeof(wh), &wh);
	if (ieee80211_has_qos(&wh)) {
		uint8_t qos[2];

		/* the firmware puts that back */
		m_copydata(m, hlen, 2, qos);
		tid = qos[0] & IEEE80211_QOS_TID;
		hlen += 2;
		wh.i_fc[0] &= ~IEEE80211_FC0_SUBTYPE_QOS;
	}
	if (len < hlen || len > TX_ROOM)
		return EMSGSIZE;
	id = sc->tx_free[sc->tx_nfree - 1];
	b = sc->txbuf.va + id * WCN_TX_BUF;
	pa = sc->txbuf.pa + id * WCN_TX_BUF;
	rest = len - hlen;
	len = sizeof(wh) + rest;
	memcpy(b, &wh, sizeof(wh));
	m_copydata(m, hlen, rest, b + sizeof(wh));

	/* where the frame is, for the hardware */
	e = sc->txext.va + id * 72;
	memset(e, 0, 72);
	*(volatile uint32_t *)(e + 24) = (uint32_t)pa;
	*(volatile uint32_t *)(e + 28) = (uint32_t)(pa >> 32) |
	    (uint32_t)len << 16;

	/* HTC header, HTT command; the start of the frame follows them */
	part = roundup(MIN(len, 52), 4);
	h = sc->txhdr.va + id * 64;
	memset(h, 0, 28);
	h[0] = sc->ep[EP_HTT].id;
	h[2] = (uint8_t)(20 + part);
	h[8] = 1;				/* a frame to send */
	h[9] = 1 | 1 << 5;			/* header present, "native" */
	if (!(wh.i_fc[1] & IEEE80211_FC1_PROTECTED))
		h[9] |= 4;			/* don't encrypt */
	flags1 = tid << 6 | 0x800;		/* and don't ask us about it */
	h[10] = (uint8_t)flags1;
	h[11] = (uint8_t)(flags1 >> 8);
	h[12] = (uint8_t)len;
	h[13] = (uint8_t)(len >> 8);
	h[14] = (uint8_t)id;
	h[15] = (uint8_t)(id >> 8);
	for (int i = 0; i < 8; i++)
		h[16 + i] = (uint8_t)((sc->txext.pa + id * 72) >> i * 8);
	h[24] = h[25] = 0xff;			/* let it find the peer */

	if ((error = wcn_htt_data(sc, sc->txhdr.pa + id * 64, 28, pa,
	    part)) == 0)
		sc->tx_nfree--;
	return error;
}

static void
wcn_tx(struct wcn *sc)
{
	struct ieee80211com *ic = &sc->sc_ic;
	struct ifnet *ifp = &ic->ic_if;
	struct ieee80211_node *ni;
	struct ieee80211_frame *wh;
	struct mbuf *m;
	uint32_t tid;
	int error;

	if (!(ifp->if_flags & IFF_RUNNING) || sc->dead)
		return;
	while (sc->tx_nfree > 0) {
		tid = TID_NONE;
		if ((m = mq_dequeue(&ic->ic_mgtq)) != NULL)
			ni = m->m_pkthdr.ph_cookie;
		else {
			if (ic->ic_state != IEEE80211_S_RUN || !sc->vdev_up ||
			    ic->ic_xflags & IEEE80211_F_TX_MGMT_ONLY ||
			    (m = ifq_dequeue(&ifp->if_snd)) == NULL)
				break;
			if (m->m_len < (int)sizeof(struct ether_header) &&
			    (m = m_pullup(m, sizeof(struct ether_header))) ==
			    NULL) {
				ifp->if_oerrors++;
				continue;
			}
			if (ifp->if_bpf != NULL)
				bpf_mtap(ifp->if_bpf, m, BPF_DIRECTION_OUT);
			/* net80211 only does this if it aggregates itself */
			if (ic->ic_bss->ni_flags & IEEE80211_NODE_QOS &&
			    mtod(m, struct ether_header *)->ether_type !=
			    htons(ETHERTYPE_EAPOL))
				tid = ieee80211_classify(ic, m);
			if ((m = ieee80211_encap(ifp, m, &ni)) == NULL) {
				ifp->if_oerrors++;
				continue;
			}
		}
		wh = mtod(m, struct ieee80211_frame *);
		if ((wh->i_fc[0] & IEEE80211_FC0_TYPE_MASK) ==
		    IEEE80211_FC0_TYPE_MGT)
			error = tx_mgmt(sc, m);
		else
			error = tx_data(sc, m, tid);
		if (error)
			ifp->if_oerrors++;
		else
			ifp->if_opackets++;
		m_freem(m);
		ieee80211_release_node(ic, ni);
	}
}

/* called with a frame in the queue: the thread sends it */
static void
wcn_ifstart(struct ifnet *ifp)
{
	wcn_wakeup(ifp->if_softc);
}

/* --- receiving --- */

static void
wcn_rx(struct wcn *sc)
{
	struct ieee80211com *ic = &sc->sc_ic;
	struct ifnet *ifp = &ic->ic_if;
	struct mbuf_list ml = MBUF_LIST_INITIALIZER();
	struct mbuf *m;

	while ((m = ml_dequeue(&sc->rx_list)) != NULL) {
		struct ieee80211_frame *wh = mtod(m, struct ieee80211_frame *);
		struct ieee80211_rxinfo rxi = { 0 };
		struct ieee80211_node *ni;
		void *c = m->m_pkthdr.ph_cookie;

		m->m_pkthdr.ph_cookie = NULL;
		if (!(ifp->if_flags & IFF_RUNNING)) {
			m_freem(m);
			continue;
		}
		if (WCN_RX_CHAN(c)) {
			rxi.rxi_chan = WCN_RX_CHAN(c);
			rxi.rxi_rssi = (int)WCN_RX_SNR(c) + NOISE_FLOOR;
		}
		if (WCN_RX_DEC(c))
			rxi.rxi_flags |= IEEE80211_RXI_HWDEC;
		ni = ieee80211_find_rxnode(ic, wh);
		ieee80211_inputm(ifp, m, ni, &rxi, &ml);
		ieee80211_release_node(ic, ni);
	}
	if (!ml_empty(&ml))
		if_input(ifp, &ml);
}

/* --- keys --- */

static int
wcn_set_key(struct ieee80211com *ic, struct ieee80211_node *ni,
    struct ieee80211_key *k)
{
	struct wcn *sc = ic->ic_softc;
	int cipher, len = k->k_len, mic = 0;
	uint8_t key[32];
	int error;

	switch (k->k_cipher) {
	case IEEE80211_CIPHER_CCMP:
		cipher = 4;
		break;
	case IEEE80211_CIPHER_TKIP:
		cipher = 2;
		mic = 8;
		break;
	default:
		return ieee80211_set_key(ic, ni, k);
	}
	if (len > (int)sizeof(key) || !sc->have_peer)
		return EINVAL;
	/* the last message of the handshake leaves first */
	wcn_tx(sc);
	memcpy(key, k->k_key, len);
	error = wcn_wmi_key(sc, sc->peer, k->k_id,
	    k->k_flags & IEEE80211_KEY_GROUP ? 1 : 0, cipher, key, len, mic);
	explicit_bzero(key, sizeof(key));
	return error;
}

static void
wcn_delete_key(struct ieee80211com *ic, struct ieee80211_node *ni,
    struct ieee80211_key *k)
{
	if (k->k_cipher != IEEE80211_CIPHER_CCMP &&
	    k->k_cipher != IEEE80211_CIPHER_TKIP) {
		ieee80211_delete_key(ic, ni, k);
		return;
	}
	/* the firmware forgets them with the peer */
	explicit_bzero(k, sizeof(*k));
}

/* --- the join --- */

static int
wcn_scan(struct wcn *sc)
{
	struct ieee80211com *ic = &sc->sc_ic;
	uint16_t freqs[nitems(chan2) + nitems(chan5)];
	int n = 0, error;

	for (int i = 1; i <= IEEE80211_CHAN_MAX; i++)
		if (ic->ic_channels[i].ic_flags && n < (int)nitems(freqs))
			freqs[n++] = ic->ic_channels[i].ic_freq;
	sc->scan_done = 0;
	error = wcn_wmi_scan(sc, freqs, n, ic->ic_des_essid, ic->ic_des_esslen);
	if (error == 0)
		sc->scanning = 1;
	return error;
}

static void
wcn_scan_stop(struct wcn *sc)
{
	if (!sc->scanning)
		return;
	if (wcn_wmi_scan_stop(sc) == 0)
		wcn_wait(sc, &sc->scan_done, 1000);
	sc->scanning = 0;
}

/* leave the network, as far as we were in one */
static void
wcn_leave(struct wcn *sc)
{
	if (sc->vdev_up)
		wcn_wmi_vdev_down(sc);
	sc->vdev_up = 0;
	if (sc->have_peer)
		wcn_wmi_peer_delete(sc, sc->peer);
	sc->have_peer = 0;
	if (sc->vdev_on)
		wcn_wmi_vdev_stop(sc);
	sc->vdev_on = 0;
	sc->beacon_lost = sc->kicked = 0;
	sc->mgt_busy = 0;
}

/* the channel as wide as both of us can */
static void
wcn_width(struct wcn *sc, struct ieee80211_node *ni, struct wcn_chan *c)
{
	struct ieee80211_channel *ch = ni->ni_chan;
	int is5 = IEEE80211_IS_CHAN_5GHZ(ch);
	int sco = ni->ni_htop0 & IEEE80211_HTOP0_SCO_MASK;

	memset(c, 0, sizeof(*c));
	c->freq = c->center = ch->ic_freq;
	c->power = 20;
	if (ch->ic_flags & IEEE80211_CHAN_PASSIVE)
		c->flags |= WCN_CHAN_PASSIVE;
	if (!ieee80211_node_supports_ht(ni)) {
		c->mode = is5 ? WCN_MODE_11A : WCN_MODE_11G;
		return;
	}
	c->flags |= WCN_CHAN_HT;
	c->mode = is5 ? WCN_MODE_11NA_HT20 : WCN_MODE_11NG_HT20;
	if (!is5)
		return;
	if (ieee80211_node_supports_vht(ni)) {
		c->flags |= WCN_CHAN_VHT;
		c->mode = WCN_MODE_11AC_VHT20;
	}
	if (!ieee80211_node_supports_ht_chan40(ni) ||
	    (sco != IEEE80211_HTOP0_SCO_SCA && sco != IEEE80211_HTOP0_SCO_SCB))
		return;
	c->center += sco == IEEE80211_HTOP0_SCO_SCA ? 10 : -10;
	if (sco == IEEE80211_HTOP0_SCO_SCA)
		c->flags |= WCN_CHAN_HT40_PLUS;
	c->mode = c->mode == WCN_MODE_11AC_VHT20 ? WCN_MODE_11AC_VHT40 :
	    WCN_MODE_11NA_HT40;
	if (c->mode == WCN_MODE_11AC_VHT40 &&
	    ieee80211_node_supports_vht_chan80(ni)) {
		c->center = 5000 + 5 * ni->ni_vht_chan_center_freq_idx0;
		c->mode = WCN_MODE_11AC_VHT80;
	}
}

static int
wcn_auth(struct wcn *sc)
{
	struct ieee80211_node *ni = sc->sc_ic.ic_bss;
	struct wcn_chan c;
	int error;

	wcn_leave(sc);
	wcn_width(sc, ni, &c);
	if ((error = wcn_wmi_vdev_start(sc, &c, ni->ni_intval,
	    MAX(ni->ni_dtimperiod, 1))) != 0)
		return error;
	sc->vdev_on = 1;
	memcpy(sc->peer, ni->ni_bssid, sizeof(sc->peer));
	if ((error = wcn_wmi_peer_create(sc, sc->peer)) != 0) {
		printf("wcn: no entry for the access point\n");
		return error;
	}
	sc->have_peer = 1;
	return 0;
}

static int
wcn_run(struct wcn *sc)
{
	struct ieee80211com *ic = &sc->sc_ic;
	struct ieee80211_node *ni = ic->ic_bss;
	struct wcn_assoc a = { 0 };
	struct wcn_chan c;
	int error;

	wcn_width(sc, ni, &c);
	a.aid = IEEE80211_AID(ni->ni_associd);
	a.caps = ni->ni_capinfo;
	a.lintval = ic->ic_lintval;
	a.nss = 1;
	a.mode = c.mode;
	a.flags = 1;				/* authenticated */
	if (ni->ni_flags & IEEE80211_NODE_QOS)
		a.flags |= 2;
	if (ic->ic_flags & IEEE80211_F_RSNON) {
		a.flags |= 4;			/* keys will come */
		if (ni->ni_rsnprotos == IEEE80211_PROTO_WPA)
			a.flags |= 0x10;
	}
	for (int i = 0; i < ni->ni_rates.rs_nrates &&
	    a.nrates < (int)sizeof(a.rates); i++) {
		uint8_t r = ni->ni_rates.rs_rates[i] & IEEE80211_RATE_VAL;
		int cck = r == 2 || r == 4 || r == 11 || r == 22;

		a.rates[a.nrates++] = r | (cck ? 0x80 : 0);
	}
	if (ni->ni_flags & IEEE80211_NODE_HT) {
		int d = (ni->ni_ampdu_param & IEEE80211_AMPDU_PARAM_SS) >> 2;

		a.flags |= 0x1000;
		a.max_mpdu = (1U << (13 + (ni->ni_ampdu_param &
		    IEEE80211_AMPDU_PARAM_LE))) - 1;
		a.density = d == 0 ? 0 : d <= 3 ? 1 : 1U << (d - 3);
		a.htcaps = ni->ni_htcaps;
		a.rate_caps = 8;
		if (ni->ni_htcaps & IEEE80211_HTCAP_LDPC)
			a.flags |= 0x10000;
		if (ni->ni_htcaps & (IEEE80211_HTCAP_SGI20 |
		    IEEE80211_HTCAP_SGI40))
			a.rate_caps |= 4;
		if (c.mode == WCN_MODE_11NA_HT40 ||
		    c.mode == WCN_MODE_11AC_VHT40 ||
		    c.mode == WCN_MODE_11AC_VHT80) {
			a.flags |= 0x2000;
			a.rate_caps |= 2;
		}
		for (int i = 0; i < 8; i++)
			a.mcs[a.nmcs++] = (uint8_t)i;	/* one stream */
	} else
		a.mode = IEEE80211_IS_CHAN_5GHZ(ni->ni_chan) ? WCN_MODE_11A :
		    WCN_MODE_11G;
	if (ni->ni_flags & IEEE80211_NODE_VHT) {
		a.flags |= 0x2000000;
		if (c.mode == WCN_MODE_11AC_VHT80)
			a.flags |= 0x4000000;
		a.vhtcaps = ni->ni_vhtcaps;
		a.max_mpdu = (1U << (13 + ((ni->ni_vhtcaps &
		    IEEE80211_VHTCAP_MAX_AMPDU_LEN_MASK) >>
		    IEEE80211_VHTCAP_MAX_AMPDU_LEN_SHIFT))) - 1;
		a.vht_rx_rate = ni->ni_vht_rx_max_lgi_mbit_s;
		a.vht_rx_mcs = ni->ni_vht_rxmcs;
		a.vht_tx_rate = ni->ni_vht_tx_max_lgi_mbit_s;
		a.vht_tx_mcs = ni->ni_vht_txmcs;
	} else if (a.mode >= WCN_MODE_11AC_VHT20)
		a.mode = a.flags & 0x2000 ? WCN_MODE_11NA_HT40 :
		    WCN_MODE_11NA_HT20;

	if ((error = wcn_wmi_assoc(sc, sc->peer, &a)) != 0 ||
	    (error = wcn_wmi_vdev_up(sc, a.aid, sc->peer)) != 0)
		return error;
	sc->vdev_up = 1;
	wcn_wmi_peer_param(sc, sc->peer, 0xff, 1);	/* wake its state up */
	wcn_wmi_powersave(sc, 0);
	wcn_wmi_vdev_param(sc, 7,
	    ic->ic_flags & IEEE80211_F_SHSLOT ? 2 : 1);
	if (ni->ni_flags & IEEE80211_NODE_QOS)
		wcn_wmi_wmm(sc, ic->ic_edca_ac);
	return 0;
}

/* only note it: whoever asks may be deep in net80211 */
static int
wcn_newstate(struct ieee80211com *ic, enum ieee80211_state nstate, int arg)
{
	struct wcn *sc = ic->ic_softc;

	sc->ns_state = nstate;
	sc->ns_arg = arg;
	sc->ns_want = 1;
	wcn_wakeup(sc);
	return 0;
}

static void
do_newstate(struct wcn *sc)
{
	struct ieee80211com *ic = &sc->sc_ic;
	struct ifnet *ifp = &ic->ic_if;
	enum ieee80211_state ns = sc->ns_state, os = ic->ic_state;
	int error = 0;

	sc->ns_want = 0;
	if (ns == IEEE80211_S_SCAN && os == ns && sc->scanning)
		return;			/* at it */
	if (ns != IEEE80211_S_SCAN || os != IEEE80211_S_SCAN)
		wcn_scan_stop(sc);
	if (ns <= IEEE80211_S_SCAN) {
		if (os == IEEE80211_S_RUN && sc->vdev_up && !sc->beacon_lost &&
		    !sc->kicked) {
			volatile int never = 0;

			/* say goodbye */
			IEEE80211_SEND_MGMT(ic, ic->ic_bss,
			    IEEE80211_FC0_SUBTYPE_DEAUTH,
			    IEEE80211_REASON_AUTH_LEAVE);
			wcn_tx(sc);
			wcn_wait(sc, &never, 20);
		}
		wcn_leave(sc);
	}

	switch (ns) {
	case IEEE80211_S_INIT:
		sc->sc_newstate(ic, ns, -1);
		return;
	case IEEE80211_S_SCAN:
		if ((error = wcn_scan(sc)) != 0)
			break;
		if (os != IEEE80211_S_SCAN)
			ieee80211_free_allnodes(ic, 0);
		ieee80211_set_link_state(ic, LINK_STATE_DOWN);
		ieee80211_node_cleanup(ic, ic->ic_bss);
		if (ifp->if_flags & IFF_DEBUG)
			printf("%s: scanning\n", ifp->if_xname);
		ic->ic_state = IEEE80211_S_SCAN;
		return;
	case IEEE80211_S_AUTH:
		error = wcn_auth(sc);
		break;
	case IEEE80211_S_RUN:
		error = wcn_run(sc);
		break;
	default:
		break;
	}
	if (error == 0) {
		sc->sc_newstate(ic, ns, sc->ns_arg);
		return;
	}
	printf("%s: %s: error %d\n", ifp->if_xname, ieee80211_state_name[ns],
	    error);
	if (!sc->dead && ns != IEEE80211_S_SCAN)
		wcn_newstate(ic, IEEE80211_S_SCAN, -1);
}

static void
wcn_up(struct wcn *sc)
{
	struct ifnet *ifp = &sc->sc_ic.ic_if;

	ifp->if_flags |= IFF_RUNNING;
	ieee80211_begin_scan(ifp);
}

static void
wcn_down(struct wcn *sc)
{
	struct ieee80211com *ic = &sc->sc_ic;
	struct ifnet *ifp = &ic->ic_if;

	wcn_newstate(ic, IEEE80211_S_INIT, -1);
	do_newstate(sc);
	ifp->if_flags &= ~IFF_RUNNING;
	ic->ic_mgt_timer = 0;
	ifq_purge(&ifp->if_snd);
}

static int
wcn_ioctl(struct ifnet *ifp, u_long cmd, caddr_t data)
{
	struct wcn *sc = ifp->if_softc;
	int error = 0, up;

	switch (cmd) {
	case SIOCSIFADDR:
		ifp->if_flags |= IFF_UP;
		/* FALLTHROUGH */
	case SIOCSIFFLAGS:
		up = (ifp->if_flags & IFF_UP) != 0;
		if (!sc->usable)
			break;		/* wcn_again() looks at it */
		if (up && !(ifp->if_flags & IFF_RUNNING))
			wcn_up(sc);
		else if (!up && ifp->if_flags & IFF_RUNNING)
			wcn_down(sc);
		break;
	case SIOCADDMULTI:
	case SIOCDELMULTI:
		error = cmd == SIOCADDMULTI ?
		    ether_addmulti((struct ifreq *)data, &sc->sc_ic.ic_ac) :
		    ether_delmulti((struct ifreq *)data, &sc->sc_ic.ic_ac);
		if (error == ENETRESET)
			error = 0;	/* all of them come in anyway */
		break;
	default:
		error = ieee80211_ioctl(ifp, cmd, data);
	}
	if (error == ENETRESET) {
		error = 0;
		if ((ifp->if_flags & (IFF_UP | IFF_RUNNING)) ==
		    (IFF_UP | IFF_RUNNING)) {
			wcn_down(sc);
			wcn_up(sc);
		}
	}
	return error;
}

static int
wcn_media_change(struct ifnet *ifp)
{
	return ieee80211_media_change(ifp);
}

/* tell the firmware the channels; the first time, make the interface */
static void
wcn_attach(struct wcn *sc, int again)
{
	struct ieee80211com *ic = &sc->sc_ic;
	struct ifnet *ifp = &ic->ic_if;
	struct wcn_chan list[nitems(chan2) + nitems(chan5)];
	int n = 0;

	ic->ic_softc = sc;
	ic->ic_phytype = IEEE80211_T_OFDM;
	ic->ic_opmode = IEEE80211_M_STA;
	ic->ic_state = IEEE80211_S_INIT;
	ic->ic_caps = IEEE80211_C_WEP | IEEE80211_C_RSN | IEEE80211_C_QOS |
	    IEEE80211_C_SHSLOT | IEEE80211_C_SHPREAMBLE | IEEE80211_C_SCANALL |
	    IEEE80211_C_SCANALLBAND;
	ic->ic_sup_rates[IEEE80211_MODE_11A] = ieee80211_std_rateset_11a;
	ic->ic_sup_rates[IEEE80211_MODE_11B] = ieee80211_std_rateset_11b;
	ic->ic_sup_rates[IEEE80211_MODE_11G] = ieee80211_std_rateset_11g;
	ic->ic_htcaps = IEEE80211_HTCAP_SGI20 | IEEE80211_HTCAP_SGI40 |
	    IEEE80211_HTCAP_CBW20_40 | IEEE80211_HTCAP_LDPC |
	    1 << IEEE80211_HTCAP_RXSTBC_SHIFT |
	    IEEE80211_HTCAP_SMPS_DIS << IEEE80211_HTCAP_SMPS_SHIFT;
	ic->ic_ampdu_params = IEEE80211_AMPDU_PARAM_SS_8 | 3;
	ic->ic_sup_mcs[0] = 0xff;
	ic->ic_tx_mcs_set = IEEE80211_TX_MCS_SET_DEFINED;
	ic->ic_vhtcaps = (sc->vht_cap & IEEE80211_VHTCAP_MAX_MPDU_LENGTH_MASK) |
	    IEEE80211_VHTCAP_RX_LDPC | IEEE80211_VHTCAP_SGI80 |
	    IEEE80211_VHTCAP_MAX_AMPDU_LEN_1024K <<
	    IEEE80211_VHTCAP_MAX_AMPDU_LEN_SHIFT;
	ic->ic_vht_rxmcs = ic->ic_vht_txmcs = 0xfffe;	/* one stream, to 9 */

	for (int i = 0; i < (int)(nitems(chan2) + nitems(chan5)); i++) {
		int is5 = i >= (int)nitems(chan2);
		int num = is5 ? chan5[i - nitems(chan2)] : chan2[i];
		struct ieee80211_channel *c = &ic->ic_channels[num];

		if (is5) {
			c->ic_freq = ieee80211_ieee2mhz(num,
			    IEEE80211_CHAN_5GHZ);
			c->ic_flags = IEEE80211_CHAN_A | IEEE80211_CHAN_HT |
			    IEEE80211_CHAN_VHT;
			c->ic_xflags = IEEE80211_CHANX_80MHZ;
			if (num != 165)
				c->ic_flags |= IEEE80211_CHAN_40MHZ;
			else
				c->ic_xflags = 0;
			/* listen first where radar or others may be */
			if (num > 48)
				c->ic_flags |= IEEE80211_CHAN_PASSIVE;
		} else {
			c->ic_freq = ieee80211_ieee2mhz(num,
			    IEEE80211_CHAN_2GHZ);
			c->ic_flags = IEEE80211_CHAN_CCK | IEEE80211_CHAN_OFDM |
			    IEEE80211_CHAN_DYN | IEEE80211_CHAN_2GHZ |
			    IEEE80211_CHAN_HT;
		}
		list[n++] = (struct wcn_chan){
			.freq = c->ic_freq, .center = c->ic_freq, .power = 20,
			.mode = is5 ? WCN_MODE_11A : WCN_MODE_11G,
			.flags = WCN_CHAN_HT | (is5 ? WCN_CHAN_VHT : 0) |
			    (is5 && num > 48 ? WCN_CHAN_PASSIVE : 0) |
			    (num >= 52 && num <= 140 ? WCN_CHAN_DFS : 0),
		};
	}
	wcn_wmi_chan_list(sc, list, n);
	if (again)
		return;

	memcpy(ic->ic_myaddr, sc->mac, ETHER_ADDR_LEN);
	strlcpy(ifp->if_xname, "wcn0", sizeof(ifp->if_xname));
	ifp->if_softc = sc;
	ifp->if_flags = IFF_BROADCAST | IFF_SIMPLEX | IFF_MULTICAST;
	ifp->if_ioctl = wcn_ioctl;
	ifp->if_start = wcn_ifstart;
	ifq_init_maxlen(&ifp->if_snd, WCN_NTX);

	srw_enter(&ifnet_lock);
	if_attach(ifp);
	ieee80211_ifattach(ifp);
	sc->sc_newstate = ic->ic_newstate;
	ic->ic_newstate = wcn_newstate;
	ic->ic_set_key = wcn_set_key;
	ic->ic_delete_key = wcn_delete_key;
	ieee80211_media_init(ifp, wcn_media_change, ieee80211_media_status);
	srw_exit(&ifnet_lock);
	printf("wcn0: WCN3990, address %s\n", ether_sprintf(ic->ic_myaddr));
}

/* until the firmware dies */
static void
wcn_work(struct wcn *sc)
{
	struct ieee80211com *ic = &sc->sc_ic;
	struct ifnet *ifp = &ic->ic_if;
	uint64_t tick = 0, now;

	while (!sc->dead) {
		mtx_enter(&sc->mtx);
		if (sc->pending == 0 && sc->work == 0)
			msleep_nsec(&sc->pending, &sc->mtx, PWAIT, "wcn",
			    1000000000ULL);
		sc->work = 0;
		mtx_leave(&sc->mtx);

		srw_enter(&ifp->if_drvlock);
		wcn_service(sc);
		wcn_rx(sc);
		if (sc->scanning && sc->scan_done) {
			sc->scanning = 0;
			if (ic->ic_state == IEEE80211_S_SCAN)
				ieee80211_end_scan(ifp);
		}
		if ((sc->beacon_lost || sc->kicked) &&
		    ic->ic_state == IEEE80211_S_RUN && !sc->ns_want) {
			printf("%s: %s\n", ifp->if_xname, sc->kicked ?
			    "the access point doesn't answer" :
			    "lost the access point");
			wcn_newstate(ic, IEEE80211_S_SCAN, -1);
		}
		if (sc->ns_want && ifp->if_flags & IFF_RUNNING)
			do_newstate(sc);
		now = getnsecuptime();
		if (now - tick >= 1000000000ULL) {
			tick = now;
			if (ifp->if_flags & IFF_RUNNING)
				ieee80211_watchdog(ifp);
			if (ifp->if_flags & IFF_DEBUG && now / 5000000000ULL !=
			    (now - 1000000000ULL) / 5000000000ULL)
				printf("%s: sent %u, dropped %u, no answer %u, "
				    "postponed %u; %d free; received bad %u, "
				    "odd %u\n", ifp->if_xname, sc->tx_stat[0],
				    sc->tx_stat[1], sc->tx_stat[2],
				    sc->tx_stat[3], sc->tx_nfree, sc->rx_bad,
				    sc->rx_odd);
		}
		wcn_tx(sc);
		srw_exit(&ifp->if_drvlock);
	}
}

/* nothing of the last run may count for the next one */
static void
wcn_reset(struct wcn *sc)
{
	for (int i = 0; i < NEP; i++)
		sc->ep[i].id = sc->ep[i].seq = 0;
	sc->credits = sc->ctl_len = 0;
	sc->service_ready = sc->ready = sc->htt_ready = sc->peer_mapped = 0;
	sc->vdev_started = sc->vdev_stopped = sc->key_done = 0;
	sc->peer_deleted = sc->scan_done = sc->beacon_lost = sc->kicked = 0;
	sc->nmemreq = 0;
	memset(sc->services, 0, sizeof(sc->services));
	sc->scanning = sc->vdev_on = sc->vdev_up = sc->have_peer = 0;
	sc->ns_want = 0;
	sc->mgt_busy = 0;
	ml_purge(&sc->rx_list);
	sc->dead = 0;
}

/*
 * The firmware is gone: the interface stays, without a link, until there is
 * a new one.  Nothing here reaches the hardware (sc->dead).
 */
static void
wcn_gone(struct wcn *sc)
{
	struct ieee80211com *ic = &sc->sc_ic;
	struct ifnet *ifp = &ic->ic_if;
	struct mbuf *m;

	srw_enter(&ifp->if_drvlock);
	sc->usable = 0;
	if (ifp->if_flags & IFF_RUNNING)
		wcn_down(sc);
	while ((m = mq_dequeue(&ic->ic_mgtq)) != NULL) {
		ieee80211_release_node(ic, m->m_pkthdr.ph_cookie);
		m_freem(m);
	}
	srw_exit(&ifp->if_drvlock);
	printf("%s: the firmware is gone\n", ifp->if_xname);
}

static void
wcn_thread(void *arg)
{
	struct wcn *sc = arg;
	struct ifnet *ifp = &sc->sc_ic.ic_if;
	int attached = 0, error;

	for (;;) {
		if ((error = wcn_hw_start(sc)) != 0 ||
		    (error = wcn_fw_start(sc)) != 0) {
			printf("wcn: not started (error %d)\n", error);
			sc->dead = 1;
		} else {
			wcn_attach(sc, attached);
			srw_enter(&ifp->if_drvlock);
			sc->usable = 1;
			if (attached && ifp->if_flags & IFF_UP)
				wcn_up(sc);
			srw_exit(&ifp->if_drvlock);
			attached = 1;
			wcn_work(sc);
			wcn_gone(sc);
		}
		wcn_hw_off(sc);
		mtx_enter(&sc->mtx);
		sc->parked = 1;
		wakeup(&sc->parked);
		while (sc->parked)
			msleep_nsec(&sc->parked, &sc->mtx, PWAIT, "wcnpark",
			    INFSLP);
		mtx_leave(&sc->mtx);
	}
}

/* modemd(8) has configured the firmware; the MAC address, or zeros */
int
wcn_start(const uint8_t *mac)
{
	static int started;

	if (!atomic_swap_uint((volatile unsigned int *)&started, 1)) {
		mtx_init(&wcn.mtx, IPL_NET);
		ml_init(&wcn.rx_list);
		memcpy(wcn.mac, mac, sizeof(wcn.mac));
		kthread_create(wcn_thread, &wcn, "wcn");
		wcn_started = 1;
		return 0;
	}
	/* again: only when the last firmware is gone */
	mtx_enter(&wcn.mtx);
	if (!wcn.parked) {
		mtx_leave(&wcn.mtx);
		return EBUSY;
	}
	wcn_reset(&wcn);
	wcn.pending = 0;
	wcn.parked = 0;
	mtx_leave(&wcn.mtx);
	wakeup(&wcn.parked);
	return 0;
}

/*
 * The firmware has crashed or is going to be stopped.  With wait, return
 * when the driver has let go of it.
 */
void
wcn_stop(int wait)
{
	if (!wcn_started)
		return;
	wcn_hw_off(&wcn);
	wcn_wakeup(&wcn);
	mtx_enter(&wcn.mtx);
	for (int i = 0; wait && !wcn.parked && i < 100; i++)
		msleep_nsec(&wcn.parked, &wcn.mtx, PWAIT, "wcnstop",
		    100000000ULL);
	mtx_leave(&wcn.mtx);
}

/* did the driver give up on it? */
int
wcn_stuck(void)
{
	return wcn_started && wcn.parked;
}

/* for a test */
int
wcn_crash(void)
{
	struct ifnet *ifp = &wcn.sc_ic.ic_if;
	int error;

	if (!wcn.usable)
		return ENXIO;
	srw_enter(&ifp->if_drvlock);
	error = wcn_wmi_hang(&wcn);
	srw_exit(&ifp->if_drvlock);
	return error;
}
