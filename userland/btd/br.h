/*
 * btd: classic Bluetooth (BR/EDR) and sound for speakers and headphones.
 * MIT license, see LICENSE.
 */
#ifndef BR_H
#define BR_H
#include "btd.h"

#define BR_MTU		1000		/* largest packet we take */
#define PSM_SDP		1
#define PSM_AVDTP	25

/* a paired speaker */
struct spk {
	struct spk *next;
	bdaddr_t addr;
	uint8_t	 key[16], keytype;
	uint8_t	 have_key, stale;
	uint8_t	 keep;			/* stay connected to it */
	char	 name[40];
};
extern struct spk *spks;

struct chan {
	struct chan *next;
	struct link *link;
	uint16_t psm, lcid, rcid;
	unsigned mtu;			/* what the other side takes */
	uint8_t	 ours;			/* we asked for it */
	uint8_t	 cfg_in, cfg_out, open;
	uint8_t	 id;			/* of our request */
};

struct av;
struct link {
	struct link *next;
	bdaddr_t addr;
	uint16_t handle;
	uint8_t	 ours, encrypted, dead, asked_auth;
	uint8_t	 id;			/* last signalling id */
	unsigned inflight, queued;
	uint8_t	 rx[4 + BR_MTU + 48];
	size_t	 rxlen;
	struct chan *chans;
	struct av *av;
};
extern struct link *links;

/* br.c */
void	 br_init(void);
int	 br_event(uint8_t, const uint8_t *, size_t);	/* 1: was ours */
void	 br_acl(uint16_t, const uint8_t *, size_t);
int	 br_sent(uint16_t, unsigned);
void	 br_flush(void);
void	 br_inquiry(int);
void	 br_pair(const bdaddr_t *, const char *);
void	 br_pair_stop(void);
void	 br_update(void);
void	 br_close(struct link *);
struct link *br_link(const bdaddr_t *);
struct spk *spk_find(const bdaddr_t *);
void	 spk_del(struct spk *);
struct chan *chan_open(struct link *, uint16_t);
void	 chan_close(struct chan *);
void	 chan_send(struct chan *, const void *, size_t);

/* a2dp.c */
void	 av_up(struct link *);		/* encrypted: go ahead */
void	 av_down(struct link *);
int	 av_accept(struct link *, uint16_t);	/* a channel for this? */
void	 av_opened(struct chan *);
void	 av_closed(struct chan *);
void	 av_input(struct chan *, const uint8_t *, size_t);
int	 av_ready(struct link *);	/* 0 no, 1 yes, 2 playing */
/* sound: 44100 Hz, stereo, 16 bit little-endian */
int	 play_begin(void);		/* 0, or -1: nothing to play on */
size_t	 play_room(void);		/* bytes */
void	 play_write(const uint8_t *, size_t);
void	 play_end(void);		/* no more; ctl_play_done() follows */
void	 play_abort(void);

/* snd.c: the sound of /dev/audio0 */
void	 snd_init(void);
void	 snd_state(int ready, int ask);	/* a speaker is there; it rests */
int	 snd_read(void *, size_t);	/* 1: got n bytes, 0: silence */
void	 snd_wanted(void);		/* a2dp.c: sound came */

/* ctl.c */
void	 ctl_br_seen(const bdaddr_t *, const uint8_t *, const char *, int);
void	 ctl_br_paired(const char *);	/* NULL: worked */
void	 ctl_play_room(void);
void	 ctl_play_done(const char *);	/* NULL: all of it was sent */

/* store.c */
int	 spk_save(void);
#endif
