/*
 * btd: Bluetooth host for the UNO Q's WCN3988 (HCI over /dev/ttyQ2).
 * Copyright (c) 2026 the unoq authors.  MIT license, see LICENSE.
 */
#ifndef BTD_H
#define BTD_H

#include <sys/types.h>
#include <stdint.h>

/* packet types on the UART (H4) */
#define H4_CMD		0x01
#define H4_ACL		0x02
#define H4_SCO		0x03
#define H4_EVT		0x04

#define HCI_OP(ogf, ocf)	((uint16_t)((ogf) << 10 | (ocf)))
#define EVT_CMD_COMPLETE	0x0e
#define EVT_CMD_STATUS		0x0f
#define EVT_LE_META		0x3e
#define EVT_VENDOR		0xff

typedef struct { uint8_t b[6]; } bdaddr_t;	/* little-endian, as on air */

static inline uint16_t
get16(const uint8_t *p)
{
	return (uint16_t)(p[0] | p[1] << 8);
}

static inline uint32_t
get32(const uint8_t *p)
{
	return get16(p) | (uint32_t)get16(p + 2) << 16;
}

static inline void
put16(uint8_t *p, unsigned v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
}

extern int verbose;
int	 parse_addr(const char *, bdaddr_t *);	/* 0, or -1 */

/* log.c */
void	 blog(const char *, ...) __attribute__((format(printf, 1, 2)));
void	 bdbg(const char *, ...) __attribute__((format(printf, 1, 2)));
void	 bdump(const char *, const uint8_t *, size_t);
const char *addr_str(const bdaddr_t *);
int64_t	 now_ms(void);

/* h4.c: packets over the UART */
int	 h4_open(const char *);
int	 h4_speed(int, int);			/* baud, flow control */
void	 h4_flush(void);
int	 h4_raw(const void *, size_t);		/* bytes, waits until sent */
int	 h4_send(uint8_t, const void *, size_t);
/* next packet: type, or 0 on timeout, -1 on error; *lenp = its length */
int	 h4_recv(uint8_t *, size_t, size_t *, int);
extern int h4_fd;
extern unsigned long h4_garbage;

/* qca.c: power up and load the WCN3988 */
int	 qca_start(const char *, int);

/* loop.c: timers and file descriptors */
typedef void (*timer_fn)(void *);
void	 timer_set(timer_fn, void *, int);	/* ms; replaces a pending one */
void	 timer_del(timer_fn, void *);
typedef void (*fd_fn)(int, int, void *);	/* fd, revents, arg */
int	 fd_add(int, int, fd_fn, void *);	/* POLLIN, ... */
void	 fd_events(int, int);
void	 fd_del(int);
void	 loop_run(void) __attribute__((noreturn));

/* hci.c */
typedef void (*hci_cb)(int, const uint8_t *, size_t, void *);
/* start-up only: send, wait; the status, or -1.  Return parameters after the
 * status go to rsp, *rsplen in: size, out: length. */
int	 hci_cmd(uint16_t, const void *, size_t, uint8_t *, size_t *);
/* queue a command; the callback gets status and return parameters */
void	 hci_post(uint16_t, const void *, size_t, hci_cb, void *);
void	 hci_input(void);
int	 hci_init(void);
void	 btd_restart(const char *) __attribute__((noreturn));
extern bdaddr_t hci_addr;
extern unsigned hci_acl_mtu, hci_acl_slots;

/* store.c: our address, and the devices we are paired with */
struct bond {
	struct bond *next;
	bdaddr_t addr;			/* identity address */
	uint8_t	 type;			/* 0 public, 1 random */
	uint8_t	 have_ltk, have_irk;
	uint8_t	 mitm;			/* pairing was confirmed by a person */
	uint8_t	 sc;
	uint8_t	 ltk[16], irk[16], rand[8];
	uint16_t ediv;
	uint8_t	 hid;			/* a keyboard/mouse: keep connecting */
	uint8_t	 stale;			/* it lost its key: leave it alone */
	char	 name[40];
	struct hog *cache;		/* what discovery found last time */
};
extern struct bond *bonds;
extern const char *store_dir;
int	 store_load(void);
int	 store_save(void);
struct bond *bond_find(uint8_t, const bdaddr_t *);	/* resolves RPAs */
struct bond *bond_add(uint8_t, const bdaddr_t *);
void	 bond_del(struct bond *);

/* crypto.c: the Security Manager's functions, values little-endian */
void	 smp_e(const uint8_t[16], const uint8_t[16], uint8_t[16]);
void	 smp_ah(const uint8_t[16], const uint8_t[3], uint8_t[3]);
void	 smp_c1(const uint8_t[16], const uint8_t[16], const uint8_t[7],
	    const uint8_t[7], uint8_t, const bdaddr_t *, uint8_t,
	    const bdaddr_t *, uint8_t[16]);
void	 smp_s1(const uint8_t[16], const uint8_t[16], const uint8_t[16],
	    uint8_t[16]);
void	 smp_f4(const uint8_t[32], const uint8_t[32], const uint8_t[16],
	    uint8_t, uint8_t[16]);
void	 smp_f5(const uint8_t[32], const uint8_t[16], const uint8_t[16],
	    const uint8_t[7], const uint8_t[7], uint8_t[16], uint8_t[16]);
void	 smp_f6(const uint8_t[16], const uint8_t[16], const uint8_t[16],
	    const uint8_t[16], const uint8_t[3], const uint8_t[7],
	    const uint8_t[7], uint8_t[16]);
uint32_t smp_g2(const uint8_t[32], const uint8_t[32], const uint8_t[16],
	    const uint8_t[16]);
int	 p256_newkey(uint8_t[32], uint8_t[64]);
int	 p256_pub(const uint8_t[32], uint8_t[64]);
int	 p256_dh(const uint8_t[32], const uint8_t[64], uint8_t[32]);
int	 same(const void *, const void *, size_t);	/* constant time */

/* conn.c: links, L2CAP */
#define CID_ATT		4
#define CID_SIG		5
#define CID_SMP		6
#define LE_MTU		517		/* largest ATT MTU we take */
struct smp;
struct att_client;
struct hog;
struct conn {
	struct conn *next;
	uint16_t handle;
	uint8_t	 central;		/* we opened it */
	uint8_t	 type;			/* peer address as used on air */
	bdaddr_t addr;
	uint8_t	 own_type;
	bdaddr_t own;
	struct bond *bond;
	uint8_t	 encrypted, mitm;
	unsigned inflight;		/* ACL fragments in the chip */
	uint8_t	 rx[4 + LE_MTU + 8];
	size_t	 rxlen, rxwant;
	unsigned mtu;			/* ATT */
	struct smp *smp;
	struct att_client *att;
	struct hog *hog;
	struct term *term;
	unsigned queued;		/* ACL fragments not yet in the chip */
	int	 dead;
};
extern struct conn *conns;
void	 conn_event(uint8_t, const uint8_t *, size_t);
void	 conn_acl(uint16_t, const uint8_t *, size_t);
void	 l2cap_send(struct conn *, uint16_t, const void *, size_t);
void	 conn_close(struct conn *, uint8_t);
void	 conn_encrypt(struct conn *, const uint8_t[16], uint16_t,
	    const uint8_t[8]);
struct conn *conn_by_addr(uint8_t, const bdaddr_t *);
const char *conn_name(struct conn *);
/* what the radio should do */
void	 le_scan(int);
int	 le_connect(uint8_t, const bdaddr_t *);	/* once, for pairing */
void	 le_connect_stop(void);
void	 le_update(void);
void	 le_bonds_changed(void);
void	 le_accept(int);		/* let new devices find us */

/* smp.c: pairing */
void	 smp_input(struct conn *, const uint8_t *, size_t);
int	 smp_pair(struct conn *);
void	 smp_encrypted(struct conn *, int);
void	 smp_ltk_request(struct conn *, const uint8_t[8], uint16_t);
void	 smp_free(struct conn *);
void	 smp_answer(struct conn *, int, uint32_t);	/* yes/no, passkey */

/* att.c */
typedef void (*att_cb)(struct conn *, int, const uint8_t *, size_t, void *);
void	 att_start(struct conn *);
void	 att_free(struct conn *);
void	 att_input(struct conn *, const uint8_t *, size_t);
/* queue a request; the callback gets the error (0, ATT code, or -1 when the
 * link went away) and the whole response */
void	 att_req(struct conn *, const uint8_t *, size_t, att_cb, void *);
void	 att_cmd(struct conn *, const uint8_t *, size_t);

/* hog.c: keyboards and mice (HID over GATT) */
void	 hog_start(struct conn *);
void	 hog_free(struct conn *);
void	 hog_drop(struct bond *);
int	 hog_battery(struct conn *);		/* percent, or -1 */
void	 hog_notify(struct conn *, uint16_t, const uint8_t *, size_t);

/* term.c: a root shell for a paired phone or computer */
int	 term_open(struct conn *);
void	 term_close(struct conn *);
void	 term_input(struct conn *, const uint8_t *, size_t);
void	 term_room(struct conn *);	/* packets went out */
#define H_TERM_OUT	11		/* its attribute handle */

/* hid.c: report descriptors, no I/O */
struct hid_field {
	uint8_t	 id;			/* report id, 0: none */
	uint8_t	 size, array, rel, sign;
	uint8_t	 slot;			/* keyboard fields: which key set */
	uint16_t bit, count;		/* place in the report */
	uint16_t page, umin, umax;	/* usages, a range or */
	uint8_t	 nusage;		/* that many, one by one */
	uint16_t usage[24];
	int32_t	 lmin;
};
#define HID_SLOTS	4
struct hid_map {
	struct hid_field f[48];
	int	 nf, nslot;
	uint8_t	 ids;			/* reports carry ids */
	uint8_t	 keys[HID_SLOTS][32];	/* held, by report */
	uint8_t	 down[32];		/* held, all together */
	uint8_t	 buttons;
	uint16_t cons[4];		/* consumer usages held */
};
struct hid_out {
	void	(*key)(void *, int, int);	/* usage, down */
	void	(*consumer)(void *, int, int);
	void	(*button)(void *, int, int);	/* 1.., down */
	void	(*motion)(void *, int, int, int, int); /* x y wheel pan */
};
int	 hid_parse(struct hid_map *, const uint8_t *, size_t);
void	 hid_input(struct hid_map *, uint8_t, const uint8_t *, size_t,
	    const struct hid_out *, void *);
void	 hid_release(struct hid_map *, const struct hid_out *, void *);

/* ctl.c: btctl's socket */
int	 ctl_init(const char *);
void	 ctl_event(const char *, ...) __attribute__((format(printf, 1, 2)));
void	 ctl_input_event(const char *, ...)
	    __attribute__((format(printf, 1, 2)));
void	 ctl_advert(uint8_t, const bdaddr_t *, const uint8_t *, size_t, int);
void	 ctl_connected(struct conn *);
void	 ctl_closed(struct conn *, int);
void	 ctl_paired(struct conn *, const char *);	/* NULL: worked */
int	 ctl_agent(struct conn *);	/* is someone there to answer? */
void	 ctl_ask(struct conn *, int, uint32_t);	/* ASK_* */
#define ASK_SHOW	0		/* type this number on the device */
#define ASK_COMPARE	1		/* same number on both? */
#define ASK_ENTER	2		/* enter the number it shows */

#endif
