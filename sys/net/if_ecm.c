/*
 * ecm0: the board's USB device-side CDC-NCM link (sys/dev/usb/dwc3.c) as
 * an Ethernet interface.  The name is from when the link was CDC-ECM.
 * dwc3 calls ecm_input() from its interrupt with its lock held: copy into
 * an mbuf and queue it for the softnet task, the same way vionet does.
 * Transmit copies each mbuf into dwc3's 16-frame queue; when it is full the
 * queue goes oactive and dwc3's ecm_txspace hook restarts it once a frame
 * has gone out.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/mbuf.h>
#include <sys/socket.h>
#include <sys/sockio.h>
#include <sys/task.h>
#include <sys/timeout.h>

#include <net/if.h>
#include <net/if_var.h>
#include <netinet/in.h>
#include <netinet/if_ether.h>
#include <net/bpf.h>

extern void (*ecm_input)(const uint8_t *, size_t);
extern void (*ecm_txspace)(void);
extern int ecm_up;
extern const uint8_t ecm_mac[6];
int	ecm_output(const void *, size_t);
int	ecm_linkup(void);

static struct arpcom ecm_ac;
static struct task ecm_restart_task;
static struct timeout ecm_link_tmo;

static void
ecm_rx(const uint8_t *frame, size_t len)
{
	struct ifnet *ifp = &ecm_ac.ac_if;
	struct mbuf_list ml = MBUF_LIST_INITIALIZER();
	struct mbuf *m;

	if (!(ifp->if_flags & IFF_RUNNING))
		return;
	m = m_devget((caddr_t)frame, len, ETHER_ALIGN);
	if (m == NULL) {
		ifp->if_iqdrops++;
		return;
	}
	ml_enqueue(&ml, m);
	if_input(ifp, &ml);
}

static void
ecm_restart(void *arg)
{
	struct ifnet *ifp = &ecm_ac.ac_if;

	if (ifq_is_oactive(&ifp->if_snd))
		ifq_restart(&ifp->if_snd);
}

/*
 * dwc3 calls this from its interrupt with its lock held.  ifq_restart()
 * may run ecm_start() right here, and ecm_output() takes that same lock:
 * defer it to a task.
 */
static void
ecm_space(void)
{
	if (ifq_is_oactive(&ecm_ac.ac_if.if_snd))
		task_add(systq, &ecm_restart_task);
}

static void
ecm_start(struct ifqueue *ifq)
{
	struct ifnet *ifp = ifq->ifq_if;
	static uint8_t buf[ETHER_MAX_LEN];
	struct mbuf *m;
	int err;

	while ((m = ifq_deq_begin(ifq)) != NULL) {
		if (m->m_pkthdr.len > (int)sizeof(buf)) {
			ifq_deq_commit(ifq, m);
			m_freem(m);
			ifp->if_oerrors++;
			continue;
		}
		m_copydata(m, 0, m->m_pkthdr.len, buf);
		err = ecm_output(buf, m->m_pkthdr.len);
		if (err == ENOBUFS) {
			ifq_deq_rollback(ifq, m);
			ifq_set_oactive(ifq);
			/* a frame may have left between the two calls */
			if (ecm_output(NULL, 0) != ENOBUFS)
				ifq_restart(ifq);
			return;
		}
		ifq_deq_commit(ifq, m);
		if (ifp->if_bpf)
			bpf_mtap_ether(ifp->if_bpf, m, BPF_DIRECTION_OUT);
		m_freem(m);
		if (err)		/* ENETDOWN: host has not opened the link */
			ifp->if_oerrors++;
	}
}

static int
ecm_ioctl(struct ifnet *ifp, u_long cmd, caddr_t data)
{
	int error = 0;

	switch (cmd) {
	case SIOCSIFADDR:
		ifp->if_flags |= IFF_UP;
		/* FALLTHROUGH */
	case SIOCSIFFLAGS:
		if (ifp->if_flags & IFF_UP)
			ifp->if_flags |= IFF_RUNNING;
		else
			ifp->if_flags &= ~IFF_RUNNING;
		break;
	case SIOCGIFMEDIA:
	case SIOCSIFMEDIA:
		error = ENOTTY;
		break;
	default:
		error = ether_ioctl(ifp, &ecm_ac, cmd, data);
	}
	if (error == ENETRESET)
		error = 0;	/* no multicast filter: we get everything */
	return error;
}

/*
 * The link state follows the host twice a second, down only when it was
 * away three times in a row.  Without it the board kept its routes through
 * the cable of a PC that was switched off, next to a working Wi-Fi.
 */
static void
ecm_link(void *arg)
{
	struct ifnet *ifp = &ecm_ac.ac_if;
	static int away;
	int state;

	away = ecm_linkup() ? 0 : away + 1;
	state = away == 0 ? LINK_STATE_FULL_DUPLEX : LINK_STATE_DOWN;
	if (ifp->if_link_state != state && (away == 0 || away >= 3)) {
		ifp->if_link_state = state;
		if_link_state_change(ifp);
	}
	timeout_add_msec(&ecm_link_tmo, 500);
}

/* after net_init(); dwc3 may attach before or after, it only uses hooks */
void
ecm_attach(void)
{
	struct ifnet *ifp = &ecm_ac.ac_if;

	task_set(&ecm_restart_task, ecm_restart, NULL);
	memcpy(ecm_ac.ac_enaddr, ecm_mac, ETHER_ADDR_LEN);
	strlcpy(ifp->if_xname, "ecm0", sizeof(ifp->if_xname));
	ifp->if_softc = &ecm_ac;
	ifp->if_flags = IFF_BROADCAST | IFF_SIMPLEX | IFF_MULTICAST;
	ifp->if_xflags = IFXF_MPSAFE;
	ifp->if_qstart = ecm_start;
	ifp->if_ioctl = ecm_ioctl;
	ifp->if_hardmtu = ETHERMTU;
	ifq_init_maxlen(&ifp->if_snd, IFQ_MAXLEN);

	srw_enter(&ifnet_lock);		/* interface configuration */
	if_attach(ifp);
	ether_ifattach(ifp);
	ifp->if_link_state = LINK_STATE_DOWN;
	srw_exit(&ifnet_lock);
	ecm_txspace = ecm_space;
	ecm_input = ecm_rx;
	timeout_set(&ecm_link_tmo, ecm_link, NULL);
	ecm_link(NULL);
	printf("ecm0: USB Ethernet (CDC-NCM), address %s\n",
	    ether_sprintf(ecm_ac.ac_enaddr));
}
