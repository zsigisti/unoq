/*
 * Messages to and from the modem processor: GLINK over shared memory.
 * MIT license, see LICENSE.
 *
 * Two 16 KiB rings in SMEM carry commands and data for named channels.
 * We use one channel, "IPCRTR": packets of the QRTR protocol, over which
 * all of the modem's services are reached.  /dev/qrtr hands them to a
 * daemon, one packet per read or write.  /dev/rmtfs is the piece of memory
 * through which the modem wants its files.
 *
 * A sender may only send what the receiver has announced room for (an
 * "intent", with a number and a size); the receiver gives it back when it
 * has taken the data out.
 */
#include <sys/systm.h>
#include <sys/conf.h>
#include <sys/fcntl.h>
#include <sys/malloc.h>
#include <sys/mutex.h>
#include <sys/poll.h>
#include <sys/proc.h>
#include <sys/rwlock.h>
#include <sys/uio.h>
#include <machine/cpufunc.h>
#include <machine/intr.h>
#include <machine/pmap.h>
#include <dev/ofw/fdt.h>
#include <dev/ofw/openfirm.h>
#include <dev/qcom/qcom.h>
#include <dev/qcom/qcmpss.h>

#define SMEM_DESC		478	/* tx tail, tx head, rx tail, rx head */
#define SMEM_TX			479
#define SMEM_RX			480
#define FIFO_SIZE		16384
#define IPC_GLINK		12	/* doorbell bit */
#define GLINK_INTID		(32 + 68)

enum { G_VERSION, G_VERSION_ACK, G_OPEN, G_CLOSE, G_OPEN_ACK, G_INTENT,
	G_RX_DONE, G_INTENT_REQ, G_INTENT_REQ_ACK, G_DATA, G_CLOSE_ACK = 11,
	G_DATA_CONT, G_READ_NOTIF, G_RX_DONE_REUSE, G_SIGNALS };
#define F_INTENT_REUSE		1

#define LCID			1	/* our number for the channel */
#define NINTENTS		12	/* standing ones, for the modem */
#define INTENT_SIZE		2048
#define MAXPKT			16384
#define MAXQUEUE		256

struct hdr {
	uint16_t cmd, p1;
	uint32_t p2;
};
struct pkt {
	struct pkt *next;
	uint32_t len;
	uint8_t	 data[];
};

static struct {
	volatile uint32_t *desc;
	volatile uint8_t *tx, *rx;
	int		rcid;		/* the modem's number, -1: not open */
	int		opened;		/* and it knows ours */
	uint32_t	next_id;	/* for intents made on request */
	struct { uint32_t id, size; uint8_t state; } in[64]; /* room there */
	int		granted;	/* answer to our request for room */
	uint8_t		*buf;		/* a message that comes in parts */
	uint32_t	have;
	int		skip;
	/* for the reader */
	struct pkt	*head, **tail;
	int		queued;
	int		open;
	int		early;		/* nobody has opened it yet */
	int		running;
} gl = { .rcid = -1, .tail = &gl.head };
enum { I_NONE, I_FREE, I_USED };

static struct rwlock tx_lock = RWLOCK_INITIALIZER("glinktx"); /* ring out */
static struct rwlock rx_lock = RWLOCK_INITIALIZER("glinkrx"); /* ring in */
static struct mutex gl_mtx = MUTEX_INITIALIZER(0);	/* the rest */
static void *glink_sel;		/* who polls /dev/qrtr */
static volatile int glink_work;	/* the thread should look at the ring */

/* --- the rings --- */

static void
copy_out(uint32_t at, const uint8_t *p, uint32_t n)
{
	while (n--) {
		gl.tx[at] = *p++;
		if (++at == FIFO_SIZE)
			at = 0;
	}
}

/* a header and data, padded to 8 bytes; tx_lock held */
static int
put(const void *h, uint32_t hlen, const void *data, uint32_t dlen)
{
	uint32_t total = roundup(hlen + dlen, 8), head, tail, room;

	for (int i = 0;; i++) {
		if (!gl.running)
			return ENXIO;
		head = gl.desc[1];
		tail = gl.desc[0];
		if (head >= FIFO_SIZE || tail >= FIFO_SIZE)
			return EIO;
		room = tail > head ? tail - head : FIFO_SIZE - head + tail;
		if (room > total + 16)
			break;
		if (i == 200)
			return ETIMEDOUT;
		tsleep_nsec(&gl.tx, 0, "glinkfull", 5000000ULL);
	}
	copy_out(head, h, hlen);
	copy_out((head + hlen) % FIFO_SIZE, data, dlen);
	__asm volatile("dsb sy" ::: "memory");
	gl.desc[1] = (head + total) % FIFO_SIZE;
	__asm volatile("dsb sy" ::: "memory");
	mpss_doorbell(IPC_GLINK);
	return 0;
}

static void
cmd(uint16_t c, uint16_t p1, uint32_t p2)
{
	struct hdr h = { c, p1, p2 };

	rw_enter_write(&tx_lock);
	put(&h, sizeof(h), NULL, 0);
	rw_exit_write(&tx_lock);
}

static uint32_t
rx_avail(void)
{
	uint32_t h = gl.desc[3], t = gl.desc[2];

	if (h >= FIFO_SIZE || t >= FIFO_SIZE)
		return 0;
	return h >= t ? h - t : FIFO_SIZE - t + h;
}

static void
rx_peek(uint32_t off, void *buf, uint32_t n)
{
	uint8_t *b = buf;
	uint32_t t = (gl.desc[2] + off) % FIFO_SIZE;

	while (n--) {
		*b++ = gl.rx[t];
		if (++t == FIFO_SIZE)
			t = 0;
	}
}

static void
rx_skip(uint32_t n)
{
	__asm volatile("dsb sy" ::: "memory");
	gl.desc[2] = (gl.desc[2] + roundup(n, 8)) % FIFO_SIZE;
}

/* --- what the modem says --- */

/* tell it that we have room for a message */
static void
give_intent(uint32_t id, uint32_t size)
{
	struct { struct hdr h; uint32_t size, id; } m = {
	    { G_INTENT, LCID, 1 }, size, id };

	rw_enter_write(&tx_lock);
	put(&m, sizeof(m), NULL, 0);
	rw_exit_write(&tx_lock);
}

static void
rx_open(uint16_t rcid, const char *name)
{
	static const char ours[] = "IPCRTR";
	struct hdr h = { G_OPEN, LCID, sizeof(ours) };

	if (strcmp(name, ours) != 0) {
		printf("glink: channel \"%s\", not used\n", name);
		return;
	}
	gl.rcid = rcid;
	cmd(G_OPEN_ACK, rcid, 0);
	rw_enter_write(&tx_lock);
	put(&h, sizeof(h), ours, sizeof(ours));
	rw_exit_write(&tx_lock);
}

static void
rx_intent(uint32_t id, uint32_t size)
{
	int slot = -1;

	mtx_enter(&gl_mtx);
	for (int i = 0; i < 64; i++) {
		if (gl.in[i].state != I_NONE && gl.in[i].id == id) {
			slot = i;
			break;
		}
		if (gl.in[i].state == I_NONE && slot < 0)
			slot = i;
	}
	if (slot >= 0) {
		gl.in[slot].id = id;
		gl.in[slot].size = size;
		gl.in[slot].state = I_FREE;
	}
	mtx_leave(&gl_mtx);
	wakeup(&gl.in);
}

static void
rx_data(const struct hdr *h, uint32_t chunk, uint32_t left)
{
	struct pkt *p;

	if (gl.have + chunk > MAXPKT || (gl.have == 0 && chunk + left > MAXPKT))
		gl.skip = 1;
	if (!gl.skip) {
		rx_peek(16, gl.buf + gl.have, chunk);
		gl.have += chunk;
	}
	rx_skip(16 + chunk);
	if (left != 0)
		return;
	/* the modem says hello once, maybe before modemd(8) has opened us */
	if (!gl.skip && h->p1 == gl.rcid && (gl.open || gl.early) &&
	    gl.queued < MAXQUEUE &&
	    (p = malloc(sizeof(*p) + gl.have, M_DEVBUF, M_WAITOK)) != NULL) {
		p->next = NULL;
		p->len = gl.have;
		memcpy(p->data, gl.buf, gl.have);
		mtx_enter(&gl_mtx);
		*gl.tail = p;
		gl.tail = &p->next;
		gl.queued++;
		mtx_leave(&gl_mtx);
		wakeup(&gl.head);
		selwakeup(&glink_sel);
	} else if (gl.open || gl.early)
		printf("glink: message of %u bytes lost\n", gl.have);
	gl.have = 0;
	gl.skip = 0;
	/* the standing ones can be used again */
	cmd(h->p2 <= NINTENTS ? G_RX_DONE_REUSE : G_RX_DONE, LCID, h->p2);
}

/* take one command; 0 when there is none */
static int
rx_one(void)
{
	struct hdr h;
	uint32_t avail = rx_avail(), w[2];
	char name[32];

	if (avail < sizeof(h))
		return 0;
	rx_peek(0, &h, sizeof(h));
	switch (h.cmd) {
	case G_VERSION:
		rx_skip(sizeof(h));
		cmd(G_VERSION_ACK, 1, h.p2 & F_INTENT_REUSE);
		break;
	case G_OPEN:
		h.p2 &= 0xffff;
		if (avail < sizeof(h) + h.p2)
			return 0;
		rx_peek(sizeof(h), name, MIN(h.p2, sizeof(name)));
		name[MIN(h.p2, sizeof(name) - 1)] = 0;
		rx_skip(sizeof(h) + h.p2);
		rx_open(h.p1, name);
		break;
	case G_OPEN_ACK:
		rx_skip(sizeof(h));
		if (h.p1 != LCID)
			break;
		for (uint32_t i = 1; i <= NINTENTS; i++)
			give_intent(i, INTENT_SIZE);
		gl.opened = 1;
		printf("glink: channel to the modem open\n");
		wakeup(&gl.opened);
		break;
	case G_CLOSE:
		rx_skip(sizeof(h));
		cmd(G_CLOSE_ACK, h.p1, 0);
		if (h.p1 == gl.rcid) {
			gl.opened = 0;
			gl.rcid = -1;
			printf("glink: the modem closed the channel\n");
		}
		break;
	case G_INTENT:
		if (h.p2 > 1024 || avail < sizeof(h) + 8 * h.p2)
			return 0;
		for (uint32_t i = 0; i < h.p2; i++) {
			rx_peek(sizeof(h) + 8 * i, w, 8);
			if (h.p1 == gl.rcid)
				rx_intent(w[1], w[0]);
		}
		rx_skip(sizeof(h) + 8 * h.p2);
		break;
	case G_RX_DONE:
	case G_RX_DONE_REUSE:
		rx_skip(sizeof(h));
		mtx_enter(&gl_mtx);
		for (int i = 0; i < 64 && h.p1 == gl.rcid; i++)
			if (gl.in[i].state == I_USED && gl.in[i].id == h.p2)
				gl.in[i].state = h.cmd == G_RX_DONE ? I_NONE :
				    I_FREE;
		mtx_leave(&gl_mtx);
		wakeup(&gl.in);
		break;
	case G_INTENT_REQ:		/* it has something larger */
		rx_skip(sizeof(h));
		if (h.p1 != gl.rcid)
			break;
		if (h.p2 <= MAXPKT)
			give_intent(++gl.next_id, h.p2);
		cmd(G_INTENT_REQ_ACK, LCID, h.p2 <= MAXPKT);
		break;
	case G_INTENT_REQ_ACK:
		rx_skip(sizeof(h));
		if (h.p1 == gl.rcid) {
			gl.granted = h.p2 ? 1 : -1;
			wakeup(&gl.in);
		}
		break;
	case G_DATA:
	case G_DATA_CONT:
		if (avail < 16)
			return 0;
		rx_peek(8, w, 8);
		if (w[0] > FIFO_SIZE) {
			printf("glink: ring out of step\n");
			gl.desc[2] = gl.desc[3];
			return 0;
		}
		if (avail < 16 + w[0])
			return 0;
		rx_data(&h, w[0], w[1]);
		break;
	case G_READ_NOTIF:
		rx_skip(sizeof(h));
		mpss_doorbell(IPC_GLINK);
		break;
	case G_VERSION_ACK:
	case G_CLOSE_ACK:
	case G_SIGNALS:
		rx_skip(sizeof(h));
		break;
	default:
		printf("glink: unknown command %u\n", h.cmd);
		gl.desc[2] = gl.desc[3];
		return 0;
	}
	return 1;
}

static int
glink_intr(void *arg, struct trapframe *tf)
{
	glink_work = 1;
	wakeup(&glink_work);
	return 1;
}

static struct pkt *
dequeue(void)
{
	struct pkt *p = gl.head;

	if (p != NULL) {
		if ((gl.head = p->next) == NULL)
			gl.tail = &gl.head;
		gl.queued--;
	}
	return p;
}

/* drop what nobody has read */
static void
flush(void)
{
	struct pkt *p;

	mtx_enter(&gl_mtx);
	while ((p = dequeue()) != NULL) {
		mtx_leave(&gl_mtx);
		free(p, M_DEVBUF, 0);
		mtx_enter(&gl_mtx);
	}
	mtx_leave(&gl_mtx);
}

static int
glink_ready(const void *arg)
{
	return glink_work;
}

static void
glink_thread(void *arg)
{
	uint32_t n;
	int timo;

	for (;;) {
		glink_work = 0;		/* what comes from now on: once more */
		__atomic_thread_fence(__ATOMIC_SEQ_CST);
		rw_enter_write(&rx_lock);
		if (gl.running && gl.rx == NULL) {
			gl.rx = mpss_smem_get(SMEM_RX, &n);
			if (gl.rx != NULL && n < FIFO_SIZE)
				gl.rx = NULL;
		}
		while (gl.running && gl.rx != NULL && rx_one())
			wakeup(&gl.tx);
		/* nothing announces the ring itself; everything in it rings */
		timo = gl.running && gl.rx == NULL ? hz / 100 : 5 * hz;
		rw_exit_write(&rx_lock);
		tsleep_unless(&glink_work, 0, "glink", timo, glink_ready, NULL);
	}
}

/* the rings must be empty before the modem looks at them */
int
glink_prepare(void)
{
	volatile uint32_t *d = mpss_smem_alloc(SMEM_DESC, 32);

	gl.tx = mpss_smem_alloc(SMEM_TX, FIFO_SIZE);
	if (gl.buf == NULL)
		gl.buf = malloc(MAXPKT, M_DEVBUF, M_WAITOK);
	if (d == NULL || gl.tx == NULL || gl.buf == NULL)
		return ENOMEM;
	d[0] = d[1] = d[2] = d[3] = 0;
	gl.desc = d;
	gl.next_id = NINTENTS;
	flush();
	gl.early = 1;
	return 0;
}

void
glink_start(void)
{
	static int once;

	gl.running = 1;
	if (!once++) {
		intr_establish(GLINK_INTID, IST_EDGE, glink_intr, NULL,
		    "glink");
		kthread_create(glink_thread, NULL, "glink");
	}
	glink_work = 1;			/* wait for the ring from now on */
	wakeup(&glink_work);
	cmd(G_VERSION, 1, F_INTENT_REUSE);
}

/* the modem has crashed or is going to be stopped: nobody there */
void
glink_stop(void)
{
	gl.running = 0;			/* whoever waits for room gives up */
	wakeup(&gl.tx);
	rw_enter_write(&rx_lock);
	gl.opened = 0;
	gl.rcid = -1;
	gl.rx = NULL;
	gl.have = 0;
	gl.skip = 0;
	mtx_enter(&gl_mtx);
	memset(gl.in, 0, sizeof(gl.in));
	mtx_leave(&gl_mtx);
	rw_exit_write(&rx_lock);
	wakeup(&gl.in);
	wakeup(&gl.opened);
	wakeup(&gl.head);
	selwakeup(&glink_sel);
}

/* --- sending --- */

/* room on the other side for n bytes: its slot, or -1 */
static int
take_intent(uint32_t n, uint32_t *id)
{
	int best = -1;

	mtx_enter(&gl_mtx);
	for (int i = 0; i < 64; i++)
		if (gl.in[i].state == I_FREE && gl.in[i].size >= n &&
		    (best < 0 || gl.in[i].size < gl.in[best].size))
			best = i;
	if (best >= 0) {
		gl.in[best].state = I_USED;
		*id = gl.in[best].id;
	}
	mtx_leave(&gl_mtx);
	return best;
}

static int
glink_send(const uint8_t *p, uint32_t n)
{
	struct { struct hdr h; uint32_t chunk, left; } m;
	uint32_t id;
	int error = 0;

	for (int i = 0; take_intent(n, &id) < 0; i++) {
		if (!gl.opened)
			return ENOTCONN;
		if (i == 100)
			return ETIMEDOUT;
		if (i % 50 == 0)
			cmd(G_INTENT_REQ, LCID, n);
		tsleep_nsec(&gl.in, 0, "glinkroom", 20000000ULL);
	}
	rw_enter_write(&tx_lock);
	for (uint32_t at = 0; at < n && error == 0; at += m.chunk) {
		m.chunk = MIN(n - at, 4096);
		m.left = n - at - m.chunk;
		m.h.cmd = at ? G_DATA_CONT : G_DATA;
		m.h.p1 = LCID;
		m.h.p2 = id;
		error = put(&m, sizeof(m), p + at, m.chunk);
	}
	rw_exit_write(&tx_lock);
	return error;
}

/* --- /dev/qrtr --- */

int
qrtr_open(void)
{
	int error = 0;

	if (!gl.running)
		return ENXIO;
	mtx_enter(&gl_mtx);
	if (gl.open)
		error = EBUSY;
	else {
		gl.open = 1;
		gl.early = 0;
	}
	mtx_leave(&gl_mtx);
	for (int i = 0; error == 0 && !gl.opened; i++) {
		if (i == 50)
			error = ETIMEDOUT;
		else
			error = tsleep_nsec(&gl.opened, PCATCH, "glinkopen",
			    100000000ULL);
		if (error == EWOULDBLOCK)
			error = 0;
		if (error)
			gl.open = 0;
	}
	return error;
}

void
qrtr_close(void)
{
	mtx_enter(&gl_mtx);
	gl.open = 0;
	mtx_leave(&gl_mtx);
	flush();
}

int
qrtr_read(struct uio *uio, int ioflag)
{
	struct pkt *p;
	int error = 0;

	mtx_enter(&gl_mtx);
	while ((p = dequeue()) == NULL && error == 0) {
		if (!gl.running)
			error = EIO;
		else if (ioflag & FNDELAY)
			error = EWOULDBLOCK;
		else
			error = msleep_nsec(&gl.head, &gl_mtx, PCATCH, "qrtr",
			    INFSLP);
	}
	mtx_leave(&gl_mtx);
	if (p != NULL) {
		error = uiomove(p->data, MIN(p->len, uio->uio_resid), uio);
		free(p, M_DEVBUF, 0);
	}
	return error;
}

int
qrtr_write(struct uio *uio)
{
	size_t n = uio->uio_resid;
	uint8_t *b;
	int error;

	if (n == 0 || n > MAXPKT)
		return EMSGSIZE;
	b = malloc(n, M_DEVBUF, M_WAITOK);
	if ((error = uiomove(b, n, uio)) == 0)
		error = glink_send(b, (uint32_t)n);
	free(b, M_DEVBUF, n);
	return error;
}

int
qrtr_poll(int events)
{
	int r = events & (POLLOUT | POLLWRNORM);

	selrecord(&glink_sel);
	if (gl.head != NULL || !gl.running)
		r |= events & (POLLIN | POLLRDNORM);
	if (!gl.running)
		r |= POLLHUP;
	return r;
}

/* --- /dev/rmtfs --- */

static volatile uint8_t *rmtfs_mem;
static size_t rmtfs_size;
static struct rwlock rmtfs_lock = RWLOCK_INITIALIZER("rmtfs");

/* the first open maps it and lets the modem in */
int
rmtfs_open(void)
{
	static const uint32_t from[] = { 3 };		/* us */
	static const uint32_t to[] = { 3, 0xf, 0x2b };	/* modem, its GPS */
	int node = fdt_find_compatible("qcom,rmtfs-mem"), error = 0;
	struct fdt_reg reg;
	int64_t r;

	rw_enter_write(&rmtfs_lock);
	if (rmtfs_mem == NULL) {
		if (node <= 0 || fdt_get_reg(fdt_node(node), 0, &reg))
			error = ENXIO;
		else if ((r = qcscm_assign_mem(reg.addr, reg.size, from, 1, to,
		    3)) != 0) {
			printf("rmtfs: memory not shared (%lld)\n",
			    (long long)r);
			error = EIO;
		} else {
			rmtfs_size = reg.size;
			rmtfs_mem = (volatile uint8_t *)pmap_mapdev_attr(
			    reg.addr, reg.size, PMAP_CACHE_NC);
			printf("rmtfs: %zu KiB at %#llx for the modem\n",
			    rmtfs_size / 1024, (unsigned long long)reg.addr);
		}
	}
	rw_exit_write(&rmtfs_lock);
	return error;
}

int
rmtfs_rw(struct uio *uio)
{
	size_t off = (size_t)uio->uio_offset;

	if (uio->uio_offset < 0 || off > rmtfs_size)
		return EINVAL;
	return uiomove((void *)(rmtfs_mem + off), MIN(uio->uio_resid,
	    rmtfs_size - off), uio);
}
