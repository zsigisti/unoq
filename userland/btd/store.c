/*
 * btd: what must survive a restart: our own address and the paired devices
 * with their keys, in two text files only root can read.
 * MIT license, see LICENSE.
 */
#include <sys/stat.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "br.h"

struct bond *bonds;
const char *store_dir = "/var/db/btd";

static int
unhex(const char *s, uint8_t *p, size_t n)
{
	if (strlen(s) != 2 * n)
		return -1;
	for (size_t i = 0; i < n; i++) {
		unsigned v;

		if (sscanf(s + 2 * i, "%2x", &v) != 1)
			return -1;
		p[i] = (uint8_t)v;
	}
	return 0;
}

static void
hex(FILE *f, const uint8_t *p, size_t n)
{
	fputc(' ', f);
	for (size_t i = 0; i < n; i++)
		fprintf(f, "%02x", p[i]);
}

/* write a file as a whole: a power cut leaves the old or the new one */
static int
replace(const char *name, void (*body)(FILE *))
{
	char path[256], tmp[256];
	FILE *f = NULL;
	int fd;

	snprintf(path, sizeof(path), "%s/%s", store_dir, name);
	snprintf(tmp, sizeof(tmp), "%s/%s.new", store_dir, name);
	if ((fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC,
	    0600)) < 0 || (f = fdopen(fd, "w")) == NULL)
		goto bad;
	body(f);
	if (fflush(f) != 0 || fsync(fd) < 0)
		goto bad;
	if (fclose(f) != 0) {
		f = NULL;
		goto bad;
	}
	f = NULL;
	if (rename(tmp, path) == 0)
		return 0;
bad:
	blog("%s: %s", path, strerror(errno));
	if (f != NULL)
		fclose(f);
	return -1;
}

static void
addr_body(FILE *f)
{
	fprintf(f, "%s\n", addr_str(&hci_addr));
}

static void
bonds_body(FILE *f)
{
	for (struct bond *b = bonds; b; b = b->next) {
		fprintf(f, "%s %u %u %u %u %u %u %u", addr_str(&b->addr),
		    b->type, b->have_ltk, b->have_irk, b->mitm, b->sc, b->hid,
		    b->ediv);
		hex(f, b->rand, 8);
		hex(f, b->ltk, 16);
		hex(f, b->irk, 16);
		fprintf(f, " %s\n", b->name);
	}
}

/* speakers */
static void
spk_body(FILE *f)
{
	for (struct spk *s = spks; s; s = s->next) {
		if (!s->have_key)
			continue;
		fprintf(f, "%s %u %u", addr_str(&s->addr), s->keytype,
		    s->keep);
		hex(f, s->key, 16);
		fprintf(f, " %s\n", s->name);
	}
}

int
spk_save(void)
{
	return replace("speakers", spk_body);
}

static void
spk_load(void)
{
	char path[256], line[256], a[18], k[33];
	struct spk **tail = &spks;
	FILE *f;

	snprintf(path, sizeof(path), "%s/speakers", store_dir);
	if ((f = fopen(path, "re")) == NULL)
		return;
	while (fgets(line, sizeof(line), f)) {
		struct spk *s = calloc(1, sizeof(*s));
		unsigned type, keep;
		int at = 0;

		if (s == NULL)
			break;
		if (sscanf(line, "%17s %u %u %32s%n", a, &type, &keep, k,
		    &at) != 4 || parse_addr(a, &s->addr) < 0 ||
		    unhex(k, s->key, 16) < 0) {
			blog("%s: ignoring a damaged line", path);
			free(s);
			continue;
		}
		s->keytype = (uint8_t)type;
		s->keep = keep != 0;
		s->have_key = 1;
		if (line[at] == ' ')
			at++;
		line[strcspn(line, "\n")] = 0;
		snprintf(s->name, sizeof(s->name), "%.39s", line + at);
		*tail = s;
		tail = &s->next;
	}
	fclose(f);
}

int
store_save(void)
{
	return replace("bonds", bonds_body);
}

int
parse_addr(const char *s, bdaddr_t *a)
{
	unsigned v[6];

	if (sscanf(s, "%2x:%2x:%2x:%2x:%2x:%2x", v + 5, v + 4, v + 3, v + 2,
	    v + 1, v) != 6)
		return -1;
	for (int i = 0; i < 6; i++)
		a->b[i] = (uint8_t)v[i];
	return 0;
}

/*
 * The chip only has its firmware's placeholder address, the same on every
 * board.  Make up one of our own once: locally administered, not multicast.
 */
static int
own_address(void)
{
	char path[256], line[64];
	FILE *f;

	snprintf(path, sizeof(path), "%s/address", store_dir);
	if ((f = fopen(path, "re")) != NULL) {
		char *ok = fgets(line, sizeof(line), f);

		fclose(f);
		if (ok && parse_addr(line, &hci_addr) == 0)
			return 0;
		blog("%s: damaged, making a new address; paired devices must "
		    "be paired again", path);
	}
	arc4random_buf(hci_addr.b, 6);
	hci_addr.b[5] = (uint8_t)((hci_addr.b[5] & 0xfc) | 2);
	hci_addr.b[2] = (uint8_t)(hci_addr.b[2] & 0x7f); /* not an inquiry code */
	return replace("address", addr_body);
}

int
store_load(void)
{
	char path[256], line[512];
	struct bond **tail = &bonds;
	FILE *f;

	if (mkdir(store_dir, 0700) < 0 && errno != EEXIST) {
		blog("%s: %s", store_dir, strerror(errno));
		return -1;
	}
	if (own_address() < 0)
		return -1;
	spk_load();
	snprintf(path, sizeof(path), "%s/bonds", store_dir);
	if ((f = fopen(path, "re")) == NULL)
		return errno == ENOENT ? 0 : -1;
	while (fgets(line, sizeof(line), f)) {
		char a[18], r[17], l[33], i[33];
		unsigned v[7];
		int at = 0;
		struct bond *b = calloc(1, sizeof(*b));

		if (b == NULL)
			break;
		if (sscanf(line, "%17s %u %u %u %u %u %u %u %16s %32s %32s%n",
		    a, v, v + 1, v + 2, v + 3, v + 4, v + 5, v + 6, r, l, i,
		    &at) != 11 || parse_addr(a, &b->addr) < 0 ||
		    unhex(r, b->rand, 8) < 0 || unhex(l, b->ltk, 16) < 0 ||
		    unhex(i, b->irk, 16) < 0) {
			blog("%s: ignoring a damaged line", path);
			free(b);
			continue;
		}
		b->type = v[0] != 0;
		b->have_ltk = v[1] != 0;
		b->have_irk = v[2] != 0;
		b->mitm = v[3] != 0;
		b->sc = v[4] != 0;
		b->hid = v[5] != 0;
		b->ediv = (uint16_t)v[6];
		if (line[at] == ' ')
			at++;
		line[strcspn(line, "\n")] = 0;
		snprintf(b->name, sizeof(b->name), "%.39s", line + at);
		*tail = b;
		tail = &b->next;
	}
	fclose(f);
	return 0;
}

struct bond *
bond_find(uint8_t type, const bdaddr_t *a)
{
	uint8_t h[3];

	for (struct bond *b = bonds; b; b = b->next)
		if (b->type == (type & 1) && !memcmp(&b->addr, a, 6))
			return b;
	/* a changing (resolvable private) address: whose key made it? */
	if ((type & 1) && (a->b[5] & 0xc0) == 0x40)
		for (struct bond *b = bonds; b; b = b->next)
			if (b->have_irk) {
				smp_ah(b->irk, a->b + 3, h);
				if (!memcmp(h, a->b, 3))
					return b;
			}
	return NULL;
}

struct bond *
bond_add(uint8_t type, const bdaddr_t *a)
{
	struct bond *b = bond_find(type, a);

	if (b != NULL)
		return b;
	if ((b = calloc(1, sizeof(*b))) == NULL)
		return NULL;
	b->type = type & 1;
	b->addr = *a;
	b->next = bonds;
	return bonds = b;
}

void
bond_del(struct bond *b)
{
	for (struct bond **p = &bonds; *p; p = &(*p)->next)
		if (*p == b) {
			*p = b->next;
			break;
		}
	for (struct conn *c = conns; c; c = c->next)
		if (c->bond == b)
			c->bond = NULL;
	hog_drop(b);
	explicit_bzero(b, sizeof(*b));
	free(b);
}
