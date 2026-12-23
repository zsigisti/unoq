/*
 * btd: the control socket.  A client sends one line and gets lines back; the
 * last is "." when it worked or "!reason".  Input events go to everyone who
 * asked for them.  MIT license, see LICENSE.
 */
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "br.h"

#define NCLIENT	8

static struct client {
	int	 fd;			/* -1: free */
	int	 input, events;		/* what it listens to */
	char	 in[256];
	size_t	 nin;
	char	 out[16384];
	size_t	 nout;
} clients[NCLIENT];

/* devices heard while scanning */
static struct seen {
	bdaddr_t a;
	uint8_t	 type;
	int	 rssi;
	uint8_t	 hid;
	char	 name[40];
} seen[256];
static int nseen;

/* the one long job: a scan, or pairing */
static struct client *job;
static enum { J_NONE, J_SCAN, J_FIND, J_CONNECT, J_PAIR,
	J_ACCEPT } stage;
static char job_name[64];
static bdaddr_t job_addr;
static int job_type;			/* CLASSIC: a speaker */
#define CLASSIC	2

static struct client *player;		/* sends sound, not commands */

static void job_timeout(void *);

/* look for devices of both kinds */
static void
scan(int on)
{
	le_scan(on);
	br_inquiry(on);
}

/* ---- output ---- */

static void
drop(struct client *k)
{
	if (k->fd < 0)
		return;
	fd_del(k->fd);
	close(k->fd);
	k->fd = -1;
	if (player == k) {
		player = NULL;
		play_abort();
	}
	if (job == k) {			/* nobody waits for it any more */
		struct conn *c;

		job = NULL;
		timer_del(job_timeout, NULL);
		if (stage == J_CONNECT) {
			le_connect_stop();
			br_pair_stop();
		}
		if (stage == J_PAIR &&
		    (c = conn_by_addr((uint8_t)job_type, &job_addr)) != NULL)
			conn_close(c, 0x13);
		stage = J_NONE;
		le_accept(0);
		scan(0);
	}
}

static void
flush(struct client *k)
{
	while (k->fd >= 0 && k->nout > 0) {
		ssize_t w = write(k->fd, k->out, k->nout);

		if (w <= 0) {
			if (w < 0 && errno != EAGAIN && errno != EINTR)
				drop(k);
			break;
		}
		k->nout -= (size_t)w;
		memmove(k->out, k->out + w, k->nout);
	}
	if (k->fd >= 0)
		fd_events(k->fd, POLLIN | (k->nout ? POLLOUT : 0));
}

static void
vsay(struct client *k, const char *fmt, va_list ap)
{
	size_t room = sizeof(k->out) - k->nout;
	int n;

	if (k->fd < 0)
		return;
	n = vsnprintf(k->out + k->nout, room, fmt, ap);
	if (n < 0 || (size_t)n + 1 >= room) {
		drop(k);		/* does not read what it asked for */
		return;
	}
	k->nout += (size_t)n;
	k->out[k->nout++] = '\n';
	flush(k);
}

static void __attribute__((format(printf, 2, 3)))
say(struct client *k, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vsay(k, fmt, ap);
	va_end(ap);
}

void
ctl_event(const char *fmt, ...)
{
	va_list ap;

	for (int i = 0; i < NCLIENT; i++)
		if (clients[i].fd >= 0 && clients[i].events) {
			va_start(ap, fmt);
			vsay(&clients[i], fmt, ap);
			va_end(ap);
		}
}

void
ctl_input_event(const char *fmt, ...)
{
	va_list ap;

	for (int i = 0; i < NCLIENT; i++)
		if (clients[i].fd >= 0 && clients[i].input) {
			va_start(ap, fmt);
			vsay(&clients[i], fmt, ap);
			va_end(ap);
		}
}

/* ---- the long job ---- */

static void
job_end(const char *err)
{
	struct client *k = job;

	int was = stage;

	timer_del(job_timeout, NULL);
	stage = J_NONE;
	job = NULL;
	if (was == J_CONNECT) {
		le_connect_stop();
		br_pair_stop();
	}
	le_accept(0);
	scan(0);
	if (k != NULL)
		say(k, err ? "!%s" : ".", err);
}

static void
job_connect(void)
{
	struct bond *b;

	if (job_type == CLASSIC) {
		struct spk *s = spk_find(&job_addr);

		if (s != NULL)
			spk_del(s);
		stage = J_CONNECT;
		say(job, "connecting to %s", addr_str(&job_addr));
		scan(0);
		br_pair(&job_addr, job_name);
		timer_set(job_timeout, NULL, 30000);
		return;
	}
	b = bond_find((uint8_t)job_type, &job_addr);
	if (b != NULL && !b->stale) {
		job_end("already paired; forget it first");
		return;
	}
	if (b != NULL)			/* the device forgot: start afresh */
		bond_del(b);
	stage = J_CONNECT;
	say(job, "connecting to %s", addr_str(&job_addr));
	scan(0);
	le_connect((uint8_t)job_type, &job_addr);
	timer_set(job_timeout, NULL, 20000);
}

static void
job_timeout(void *arg)
{
	(void)arg;
	switch (stage) {
	case J_SCAN:
		for (int i = 0; i < nseen; i++)
			say(job, "%s %s %4d dBm%s%s%s", addr_str(&seen[i].a),
			    seen[i].type == CLASSIC ? "classic" :
			    seen[i].type ? "random" : "public", seen[i].rssi,
			    seen[i].hid == 2 ? " [sound]" : seen[i].hid ? " [input]" : "",
			    seen[i].name[0] ? " " : "", seen[i].name);
		job_end(NULL);
		break;
	case J_FIND:
		job_end("not found; is it in pairing mode?");
		break;
	case J_ACCEPT:
		job_end("nobody came");
		break;
	case J_CONNECT:
		job_end("it does not answer");
		break;
	default:
		break;
	}
}

static struct seen *
seen_get(uint8_t type, const bdaddr_t *a)
{
	int i;

	for (i = 0; i < nseen; i++)
		if (seen[i].type == type && !memcmp(&seen[i].a, a, 6))
			return &seen[i];
	if (nseen == 256)
		return NULL;
	nseen++;
	memset(&seen[i], 0, sizeof(seen[i]));
	seen[i].a = *a;
	seen[i].type = type;
	return &seen[i];
}

/* is this the device someone wants to pair with? */
static void
seen_check(struct seen *s)
{
	if (stage != J_FIND)
		return;
	if (job_name[0] ? strcmp(s->name, job_name) != 0 :
	    memcmp(&s->a, &job_addr, 6) != 0)
		return;
	job_addr = s->a;
	job_type = s->type;
	if (s->name[0])
		strlcpy(job_name, s->name, sizeof(job_name));
	job_connect();
}

void
ctl_br_seen(const bdaddr_t *a, const uint8_t *cod, const char *name, int rssi)
{
	struct seen *s = seen_get(CLASSIC, a);

	if (s == NULL)
		return;
	s->rssi = rssi;
	if ((cod[1] & 0x1f) == 4)	/* speakers and headphones */
		s->hid = 2;
	if (name[0])
		strlcpy(s->name, name, sizeof(s->name));
	seen_check(s);
}

void
ctl_br_paired(const char *err)
{
	if (stage != J_CONNECT || job_type != CLASSIC)
		return;
	if (err == NULL)
		say(job, "paired");
	stage = J_PAIR;			/* nothing left to stop */
	job_end(err);
}

void
ctl_advert(uint8_t type, const bdaddr_t *a, const uint8_t *d, size_t n,
    int rssi)
{
	struct seen *s = seen_get(type, a);

	if (s == NULL)
		return;
	s->rssi = rssi;
	for (size_t k = 0; k + 1 < n && d[k] && k + 1 + d[k] <= n;
	    k += 1u + d[k]) {
		const uint8_t *v = d + k + 2;
		size_t len = d[k] - 1u;

		if (d[k + 1] == 0x08 || d[k + 1] == 0x09) {
			if (len > sizeof(s->name) - 1)
				len = sizeof(s->name) - 1;
			for (size_t j = 0; j < len; j++)
				s->name[j] = v[j] < ' ' || v[j] == 0x7f ? '?' :
				    (char)v[j];
			s->name[len] = 0;
		} else if (d[k + 1] == 0x02 || d[k + 1] == 0x03)
			for (; len >= 2; v += 2, len -= 2)
				s->hid |= get16(v) == 0x1812;
	}
	seen_check(s);
}

void
ctl_connected(struct conn *c)
{
	ctl_event("connected %s", conn_name(c));
	if (stage != J_CONNECT || !c->central || c->type != job_type ||
	    memcmp(&c->addr, &job_addr, 6))
		return;
	stage = J_PAIR;
	timer_del(job_timeout, NULL);
	say(job, "connected, pairing");
	smp_pair(c);
}

void
ctl_closed(struct conn *c, int why)
{
	ctl_event("disconnected %s (%#x)", conn_name(c), why);
}

static int
is_job(struct conn *c)
{
	return stage == J_PAIR && c->type == job_type &&
	    !memcmp(&c->addr, &job_addr, 6);
}

void
ctl_paired(struct conn *c, const char *err)
{
	ctl_event("pairing %s: %s", conn_name(c), err ? err : "done");
	if (!is_job(c))
		return;
	if (err == NULL)
		say(job, "paired%s", c->bond && c->bond->mitm ? "" :
		    " (nobody could check who the device is)");
	job_end(err);
}

int
ctl_agent(struct conn *c)
{
	if (stage == J_ACCEPT && !c->central) {	/* the one we wait for */
		stage = J_PAIR;
		timer_del(job_timeout, NULL);
		job_type = c->type;
		job_addr = c->addr;
		say(job, "%s wants to pair", addr_str(&c->addr));
	}
	return job != NULL && is_job(c);
}

void
ctl_ask(struct conn *c, int what, uint32_t v)
{
	if (!is_job(c)) {
		smp_answer(c, 0, 0);
		return;
	}
	switch (what) {
	case ASK_SHOW:
		say(job, "type %06u on the device, then Enter", v);
		break;
	case ASK_COMPARE:
		say(job, "?does the device show %06u? (yes/no)", v);
		break;
	case ASK_ENTER:
		say(job, "?which number does the device show?");
		break;
	}
}

/* ---- sound ---- */

/* the client's next bytes are sound, as much as fits */
static void
player_read(struct client *k)
{
	static uint8_t b[16384];
	size_t room = play_room();
	ssize_t r;

	if (room > sizeof(b))
		room = sizeof(b);
	r = room ? read(k->fd, b, room) : -1;
	if (r > 0)
		play_write(b, (size_t)r);
	else if (r == 0) {
		play_end();
		fd_events(k->fd, 0);
		return;
	} else if (room && errno != EAGAIN && errno != EINTR) {
		drop(k);
		return;
	}
	if (play_room() == 0)
		fd_events(k->fd, 0);	/* until ctl_play_room() */
}

void
ctl_play_room(void)
{
	if (player != NULL && play_room() >= 4096)
		fd_events(player->fd, POLLIN);
}

void
ctl_play_done(const char *err)
{
	struct client *k = player;

	if (k == NULL)
		return;
	player = NULL;
	say(k, err ? "!%s" : ".", err);
}

static struct spk *
spk_named(const char *s)
{
	bdaddr_t a;

	if (parse_addr(s, &a) == 0)
		return spk_find(&a);
	for (struct spk *k = spks; k; k = k->next)
		if (!strcmp(k->name, s))
			return k;
	return NULL;
}

/* ---- commands ---- */

static struct bond *
bond_named(const char *s)
{
	bdaddr_t a;
	int addr = parse_addr(s, &a) == 0;

	for (struct bond *b = bonds; b; b = b->next)
		if (addr ? !memcmp(&b->addr, &a, 6) : !strcmp(b->name, s))
			return b;
	return NULL;
}

static void
command(struct client *k, char *line)
{
	char *arg = strchr(line, ' ');
	struct bond *b;
	struct spk *sp;

	if (arg != NULL)
		*arg++ = 0;
	else
		arg = line + strlen(line);
	if (k == job && stage == J_PAIR) {	/* an answer */
		struct conn *c = conn_by_addr((uint8_t)job_type, &job_addr);
		char *end;
		unsigned long v = strtoul(line, &end, 10);

		if (c == NULL)
			return;
		if (*line && *end == 0 && v < 1000000)
			smp_answer(c, 1, (uint32_t)v);
		else
			smp_answer(c, !strcmp(line, "yes"), 0);
	} else if (!strcmp(line, "status")) {
		say(k, "address %s", addr_str(&hci_addr));
		for (b = bonds; b; b = b->next) {
			struct conn *c;
			char bat[24] = "";

			for (c = conns; c && c->bond != b; c = c->next)
				;
			if (c && hog_battery(c) >= 0)
				snprintf(bat, sizeof(bat), ", battery %d %%",
				    hog_battery(c));
			say(k, "%s %s%s%s%s%s%s%s", addr_str(&b->addr),
			    c ? "connected" : b->stale ?
			    "has forgotten us, pair again" : "away", b->hid ? ", input" : "",
			    c && c->term ? ", terminal" : "",
			    b->mitm ? "" : ", unverified", bat,
			    b->name[0] ? " " : "", b->name);
		}
		for (sp = spks; sp; sp = sp->next) {
			struct link *l = br_link(&sp->addr);
			int r = l ? av_ready(l) : 0;

			say(k, "%s %s, speaker %s", addr_str(&sp->addr),
			    r == 2 ? "playing" : r ? "ready" : l ?
			    "connecting" : sp->stale ?
			    "has forgotten us, pair again" : sp->keep ?
			    "away" : "disconnected", sp->name);
		}
		say(k, ".");
	} else if (!strcmp(line, "play")) {
		if (player != NULL)
			say(k, "!something else is playing");
		else if (play_begin() < 0)
			say(k, "!no speaker is connected");
		else {
			player = k;
			say(k, ">");
		}
	} else if (!strcmp(line, "connect") || !strcmp(line, "disconnect")) {
		if ((sp = spk_named(arg)) == NULL) {
			say(k, "!not paired with that speaker");
			return;
		}
		sp->keep = line[0] == 'c';
		if (!sp->keep && br_link(&sp->addr) != NULL)
			br_close(br_link(&sp->addr));
		br_update();
		say(k, spk_save() < 0 ? "!cannot save" : ".");
	} else if (!strcmp(line, "scan") || !strcmp(line, "pair")) {
		int secs = line[0] == 's' && *arg ? atoi(arg) : 8;

		if (stage != J_NONE) {
			say(k, "!busy with another scan or pairing");
			return;
		}
		job = k;
		nseen = 0;
		if (line[0] == 's') {
			stage = J_SCAN;
			timer_set(job_timeout, NULL,
			    1000 * (secs < 1 ? 1 : secs > 120 ? 120 : secs));
			scan(1);
			return;
		}
		if (*arg == 0) {
			job = NULL;
			say(k, "!pair what? an address or a name");
			return;
		}
		job_name[0] = 0;
		if (parse_addr(arg, &job_addr) < 0)
			strlcpy(job_name, arg, sizeof(job_name));
		if (((b = bond_named(arg)) != NULL && !b->stale) ||
		    ((sp = spk_named(arg)) != NULL && !sp->stale)) {
			job = NULL;
			say(k, "!already paired; forget it first");
			return;
		}
		stage = J_FIND;
		say(k, "looking for %s", arg);
		timer_set(job_timeout, NULL, 30000);
		scan(1);
	} else if (!strcmp(line, "accept")) {
		if (stage != J_NONE) {
			say(k, "!busy with another scan or pairing");
			return;
		}
		job = k;
		stage = J_ACCEPT;
		say(k, "waiting two minutes; connect to \"unoq\" and open its "
		    "terminal (UART) service");
		timer_set(job_timeout, NULL, 120000);
		le_accept(1);
	} else if (!strcmp(line, "forget") &&
	    (sp = spk_named(arg)) != NULL) {
		spk_del(sp);
		say(k, spk_save() < 0 ? "!cannot save" : ".");
	} else if (!strcmp(line, "forget")) {
		if ((b = bond_named(arg)) == NULL) {
			say(k, "!not paired with that");
			return;
		}
		for (struct conn *c = conns; c; c = c->next)
			if (c->bond == b)
				conn_close(c, 0x13);
		bond_del(b);
		if (store_save() < 0)
			say(k, "!cannot save");
		else
			say(k, ".");
		le_bonds_changed();
	} else if (!strcmp(line, "input")) {
		k->input = k->events = 1;
	} else if (!strcmp(line, "events")) {
		k->events = 1;
	} else
		say(k, "!unknown command");
}

/* ---- the socket ---- */

static void
client_fd(int fd, int rev, void *arg)
{
	struct client *k = arg;
	ssize_t r;
	char *nl;

	(void)rev;
	flush(k);
	if (k->fd < 0)
		return;
	if (k == player) {
		player_read(k);
		return;
	}
	r = read(fd, k->in + k->nin, sizeof(k->in) - 1 - k->nin);
	if (r < 0 && (errno == EAGAIN || errno == EINTR))
		return;
	if (r <= 0) {
		drop(k);
		return;
	}
	k->nin += (size_t)r;
	k->in[k->nin] = 0;
	while (k->fd >= 0 && (nl = memchr(k->in, '\n', k->nin)) != NULL) {
		char line[256];
		size_t n = (size_t)(nl - k->in);

		memcpy(line, k->in, n);
		line[n] = 0;
		k->nin -= n + 1;
		memmove(k->in, nl + 1, k->nin);
		command(k, line);
	}
	if (k->fd >= 0 && k->nin == sizeof(k->in) - 1)
		drop(k);
}

static void
accept_fd(int fd, int rev, void *arg)
{
	int s = accept4(fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);

	(void)rev, (void)arg;
	if (s < 0)
		return;
	for (int i = 0; i < NCLIENT; i++)
		if (clients[i].fd < 0) {
			struct client *k = &clients[i];

			k->input = k->events = 0;
			k->nin = k->nout = 0;
			if (fd_add(s, POLLIN, client_fd, k) < 0)
				break;
			k->fd = s;
			return;
		}
	close(s);
}

int
ctl_init(const char *path)
{
	struct sockaddr_un sun = { .sun_family = AF_UNIX };
	mode_t old;
	int s, r;

	for (int i = 0; i < NCLIENT; i++)
		clients[i].fd = -1;
	strlcpy(sun.sun_path, path, sizeof(sun.sun_path));
	if ((s = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC,
	    0)) < 0)
		return -1;
	unlink(path);
	old = umask(0177);		/* root only */
	r = bind(s, (struct sockaddr *)&sun, sizeof(sun));
	umask(old);
	if (r < 0 || listen(s, 8) < 0) {
		close(s);
		return -1;
	}
	return fd_add(s, POLLIN, accept_fd, NULL);
}
