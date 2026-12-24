/* modemd: the parts and what they share.  MIT license, see LICENSE. */
#ifndef MODEMD_H
#define MODEMD_H
#include <stddef.h>
#include <stdint.h>

#define NODE_US		1
#define PORT_CTRL	0xfffffffeu
#define PORT_RMTFS	1		/* our ports */
#define PORT_TFTP	2
#define PORT_SERVREG	3
#define PORT_WLFW	4
#define PORT_SESSION	0x4000		/* one per file transfer, upwards */

struct from {
	uint32_t node, port;
};

/* a QMI message being put together */
struct msg {
	uint8_t	 b[8192];
	size_t	 n;
};

extern const char *fwdir, *statedir;
extern int verbose;

void	 mlog(const char *, ...) __attribute__((format(printf, 1, 2)));
void	 qrtr_send(uint32_t sport, struct from to, const void *, size_t);
void	 pump(int ms);		/* handle what comes within that time */
int64_t	 now_ms(void);

/* qmi.c */
uint32_t get(const uint8_t *, int bytes);
void	 msg_start(struct msg *, int type, unsigned txn, unsigned id);
void	 msg_add(struct msg *, uint8_t tlv, const void *, size_t);
void	 msg_num(struct msg *, uint8_t tlv, uint64_t, int bytes);
void	 msg_result(struct msg *, int error);
size_t	 msg_end(struct msg *);
const uint8_t *tlv(const uint8_t *, size_t, uint8_t, size_t *len);
#define QMI_REQ		0
#define QMI_RESP	2
#define QMI_IND		4
#define QMI_ID(p)	get((p) + 3, 2)
#define QMI_TXN(p)	get((p) + 1, 2)

/* services.c: what the modem wants from us */
int	 services_init(void);
void	 rmtfs_input(struct from, const uint8_t *, size_t);
void	 servreg_input(struct from, const uint8_t *, size_t);
void	 tftp_input(struct from, const uint8_t *, size_t);
void	 session_input(uint32_t port, struct from, const uint8_t *, size_t);

/* wlan.c: what we want from it */
void	 wlfw_server(struct from);
void	 wlfw_input(const uint8_t *, size_t);
int	 wlan_run(void);	/* 1: it works, -1: it will not */
#endif
