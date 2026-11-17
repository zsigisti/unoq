/*
 * Link test for the USB Ethernet (CDC-ECM) function until the OpenBSD
 * network stack is ported: answers ARP and ICMP echo for 10.0.0.2, so
 * "ping 10.0.0.2" from the host proves frames go both ways.
 * Boot option "netprobe"; nothing else uses it.
 */
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/lock.h>

extern void (*ecm_input)(const uint8_t *, size_t);
int	ecm_output(const void *, size_t);
extern const uint8_t ecm_mac[6];

static const uint8_t my_ip[4] = { 10, 0, 0, 2 };

#define RXQ	16
static struct {
	uint16_t len;
	uint8_t	 data[1536];
} rxq[RXQ];
static volatile unsigned rxq_head, rxq_tail;
static struct spinlock rxq_lock;
static int rxq_chan;
static unsigned long n_rx, n_arp, n_ping, n_drop;

/* interrupt context, controller lock held: copy and wake the thread */
static void
probe_input(const uint8_t *f, size_t len)
{
	spin_lock(&rxq_lock);
	unsigned n = (rxq_tail + 1) % RXQ;
	if (n == rxq_head || len > sizeof(rxq[0].data)) {
		if (n_drop++ % 100 == 0)
			printf("netprobe: receive queue full, %lu dropped\n",
			    n_drop);
	}
	else {
		rxq[rxq_tail].len = (uint16_t)len;
		memcpy(rxq[rxq_tail].data, f, len);
		rxq_tail = n;
	}
	spin_unlock(&rxq_lock);
	wakeup(&rxq_chan);
}

static uint16_t
cksum(const uint8_t *p, size_t n)
{
	uint32_t s = 0;

	for (size_t i = 0; i + 1 < n; i += 2)
		s += (uint32_t)p[i] << 8 | p[i + 1];
	if (n & 1)
		s += (uint32_t)p[n - 1] << 8;
	while (s >> 16)
		s = (s & 0xffff) + (s >> 16);
	return (uint16_t)~s;
}

static void
put16(uint8_t *p, uint16_t v)
{
	p[0] = v >> 8;
	p[1] = v & 0xff;
}

static void
handle(uint8_t *f, size_t len)
{
	uint16_t type = (uint16_t)(f[12] << 8 | f[13]);

	n_rx++;
	if (type == 0x0806 && len >= 42 && f[21] == 1 &&	/* ARP request */
	    memcmp(f + 38, my_ip, 4) == 0) {
		uint8_t r[60];
		memset(r, 0, sizeof(r));
		memcpy(r, f + 6, 6);			/* to the asker */
		memcpy(r + 6, ecm_mac, 6);
		r[12] = 0x08; r[13] = 0x06;
		memcpy(r + 14, f + 14, 6);		/* htype, ptype, sizes */
		r[20] = 0; r[21] = 2;			/* reply */
		memcpy(r + 22, ecm_mac, 6);
		memcpy(r + 28, my_ip, 4);
		memcpy(r + 32, f + 22, 10);		/* their MAC + IP */
		ecm_output(r, sizeof(r));
		if (++n_arp == 1)
			printf("netprobe: first ARP answered (%lu frames in)\n",
			    n_rx);
		return;
	}
	if (type == 0x0800 && len >= 34) {
		uint8_t *ip = f + 14;
		size_t hl = (ip[0] & 0xf) * 4, tl = (size_t)(ip[2] << 8 | ip[3]);
		if ((ip[0] >> 4) != 4 || hl < 20 || tl > len - 14 ||
		    memcmp(ip + 16, my_ip, 4) != 0 || ip[9] != 1)
			return;
		uint8_t *ic = ip + hl;
		if (tl < hl + 8 || ic[0] != 8)		/* echo request */
			return;
		uint8_t mac[6], src[4];
		memcpy(mac, f + 6, 6);
		memcpy(f + 6, ecm_mac, 6);
		memcpy(f, mac, 6);
		memcpy(src, ip + 12, 4);
		memcpy(ip + 12, my_ip, 4);
		memcpy(ip + 16, src, 4);
		ip[8] = 64;				/* TTL */
		ip[10] = ip[11] = 0;
		put16(ip + 10, cksum(ip, hl));
		ic[0] = 0;				/* echo reply */
		ic[2] = ic[3] = 0;
		put16(ic + 2, cksum(ic, tl - hl));
		ecm_output(f, 14 + tl);
		if (++n_ping == 1)
			printf("netprobe: first ping answered\n");
	}
}

static void
probe_thread(void *arg)
{
	static uint8_t frame[1536];

	KERNEL_LOCK();
	for (;;) {
		while (rxq_head != rxq_tail) {
			size_t len;
			spin_lock(&rxq_lock);
			len = rxq[rxq_head].len;
			memcpy(frame, rxq[rxq_head].data, len);
			rxq_head = (rxq_head + 1) % RXQ;
			spin_unlock(&rxq_lock);
			handle(frame, len);
		}
		tsleep(&rxq_chan, 0, "netprobe", hz);
	}
}

void
ecm_probe_start(void)
{
	if (!cmdline_get("netprobe"))
		return;
	ecm_input = probe_input;
	kthread_create(probe_thread, NULL, "netprobe");
	printf("netprobe: answering ARP and ping for 10.0.0.2 on the USB "
	    "Ethernet link\n");
}
