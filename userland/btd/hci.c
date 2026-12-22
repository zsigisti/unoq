/* btd: HCI commands and events.  MIT license, see LICENSE. */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include "btd.h"

#define OP_WRITE_ADDR	0xfc14
#define OP_LOGGING	0xfc17

bdaddr_t hci_addr;
unsigned hci_acl_mtu, hci_acl_slots;

/* ---- start-up: one command at a time ---- */

int
hci_cmd(uint16_t op, const void *param, size_t n, uint8_t *rsp, size_t *rsplen)
{
	uint8_t b[3 + 255], ev[1100];
	int64_t end = now_ms() + 2000;
	size_t len;
	int type;

	put16(b, op);
	b[2] = (uint8_t)n;
	if (n)
		memcpy(b + 3, param, n);
	if (h4_send(H4_CMD, b, 3 + n) < 0)
		return -1;
	while (now_ms() < end) {
		type = h4_recv(ev, sizeof(ev), &len, (int)(end - now_ms()));
		if (type < 0)
			return -1;
		if (type == 0)
			break;
		if (type != H4_EVT)
			continue;
		if (ev[0] == EVT_CMD_COMPLETE && len >= 5 &&
		    get16(ev + 3) == op) {
			size_t m = len > 6 ? len - 6 : 0;

			if (rsplen) {
				if (m > *rsplen)
					m = *rsplen;
				memcpy(rsp, ev + 6, m);
				*rsplen = m;
			}
			return len >= 6 ? ev[5] : 0;
		}
		if (ev[0] == EVT_CMD_STATUS && len >= 6 && get16(ev + 4) == op) {
			if (rsplen)
				*rsplen = 0;
			return ev[2];
		}
	}
	blog("command %#06x: no answer", op);
	errno = ETIMEDOUT;
	return -1;
}

/* ---- running: a queue ---- */

struct cmd {
	struct cmd *next;
	uint16_t op;
	hci_cb	 cb;
	void	*arg;
	size_t	 n;
	uint8_t	 b[3 + 255];
};
static struct cmd *cmdq, **cmdtail = &cmdq, *cmdnow;

static void
cmd_timeout(void *arg)
{
	(void)arg;
	btd_restart("the chip does not answer a command");
}

static void
cmd_next(void)
{
	if (cmdnow != NULL || cmdq == NULL)
		return;
	cmdnow = cmdq;
	if ((cmdq = cmdq->next) == NULL)
		cmdtail = &cmdq;
	if (h4_send(H4_CMD, cmdnow->b, cmdnow->n) < 0)
		btd_restart("cannot send to the chip");
	timer_set(cmd_timeout, NULL, 4000);
}

void
hci_post(uint16_t op, const void *param, size_t n, hci_cb cb, void *arg)
{
	struct cmd *c = malloc(sizeof(*c));

	if (c == NULL)
		btd_restart("out of memory");
	c->next = NULL;
	c->op = op;
	c->cb = cb;
	c->arg = arg;
	c->n = 3 + n;
	put16(c->b, op);
	c->b[2] = (uint8_t)n;
	if (n)
		memcpy(c->b + 3, param, n);
	*cmdtail = c;
	cmdtail = &c->next;
	cmd_next();
}

static void
cmd_done(uint16_t op, int status, const uint8_t *rsp, size_t n)
{
	struct cmd *c = cmdnow;

	if (c == NULL || c->op != op)
		return;			/* op 0 only grants credits */
	timer_del(cmd_timeout, NULL);
	cmdnow = NULL;
	if (status)
		bdbg("command %#06x: status %#x", op, status);
	if (c->cb)
		c->cb(status, rsp, n, c->arg);
	free(c);
	cmd_next();
}

void
hci_input(void)
{
	uint8_t b[1100];
	size_t len;
	int type;

	while ((type = h4_recv(b, sizeof(b), &len, 0)) > 0) {
		if (type == H4_ACL) {
			conn_acl(get16(b), b + 4, len - 4);
			continue;
		}
		if (type != H4_EVT)
			continue;
		if (b[0] == EVT_CMD_COMPLETE && len >= 5)
			cmd_done(get16(b + 3), len > 5 ? b[5] : 0, b + 6,
			    len > 6 ? len - 6 : 0);
		else if (b[0] == EVT_CMD_STATUS && len >= 6)
			cmd_done(get16(b + 4), b[2], NULL, 0);
		else if (b[0] == 0x10)
			btd_restart("the chip reports a hardware error");
		else
			conn_event(b[0], b + 2, len - 2);
	}
	if (type < 0)
		btd_restart(strerror(errno));
}

int
hci_init(void)
{
	/* all events, and the LE meta event; the defaults leave that one out */
	static const uint8_t evmask[8] =
	    { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x3f };
	/* LE: all of 4.2 but the two for keys and Diffie-Hellman, which we do
	 * ourselves */
	static const uint8_t lemask[8] = { 0x7f, 0x02, 0, 0, 0, 0, 0, 0 };
	uint8_t r[16];
	size_t n;
	int st;

	for (int i = 0; i < 6; i++)		/* this one goes high to low */
		r[i] = hci_addr.b[5 - i];
	if ((st = hci_cmd(OP_WRITE_ADDR, r, 6, NULL, NULL)) != 0)
		blog("cannot set our address (%d)", st);
	/* no log packets on the UART; harmless if the chip refuses */
	hci_cmd(OP_LOGGING, "\x14\0", 2, NULL, NULL);
	if ((st = hci_cmd(HCI_OP(3, 0x03), NULL, 0, NULL, NULL)) != 0)
		goto bad;
	n = sizeof(r);
	if ((st = hci_cmd(HCI_OP(4, 0x09), NULL, 0, r, &n)) != 0 || n < 6)
		goto bad;
	if (memcmp(hci_addr.b, r, 6)) {
		blog("the chip kept its address %s",
		    addr_str((const bdaddr_t *)r));
		memcpy(hci_addr.b, r, 6);
	}
	n = sizeof(r);
	if ((st = hci_cmd(HCI_OP(8, 0x02), NULL, 0, r, &n)) != 0 || n < 3)
		goto bad;
	hci_acl_mtu = get16(r);
	hci_acl_slots = r[2];
	if (hci_acl_mtu == 0 || hci_acl_slots == 0) {	/* shared buffers */
		n = sizeof(r);
		if ((st = hci_cmd(HCI_OP(4, 0x05), NULL, 0, r, &n)) != 0 ||
		    n < 7)
			goto bad;
		hci_acl_mtu = get16(r);
		hci_acl_slots = get16(r + 3);
	}
	if (hci_acl_mtu < 27 || hci_acl_slots == 0) {
		st = 0;
		goto bad;
	}
	if ((st = hci_cmd(HCI_OP(3, 0x01), evmask, 8, NULL, NULL)) != 0 ||
	    (st = hci_cmd(HCI_OP(8, 0x01), lemask, 8, NULL, NULL)) != 0)
		goto bad;
	/* stay on the 1 Mbit/s radio mode, whatever the other side asks for */
	hci_cmd(HCI_OP(8, 0x31), "\0\1\1", 3, NULL, NULL);
	return 0;
bad:
	blog("controller setup failed (%d)", st);
	return -1;
}
