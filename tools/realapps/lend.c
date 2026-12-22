/*
 * lend: lend the blocks of one file to another OS as a disk.
 *   lend mark <file> <MiB>       (unoq) fill a file with signed 16 KiB blocks
 *   lend find <rawdev> <startsect> <nsect> <map>   (unoq) which disk sectors
 *        hold them: "sector nsectors" lines in file order, checked complete
 *   lend dm <partition> <its start sector> <map> <name>  (Linux) check every
 *        signature through the partition, then make the disk /dev/<name>
 */
#include <sys/types.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <err.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#ifdef __linux__
#include <linux/dm-ioctl.h>
#include <sys/sysmacros.h>
#endif
#define BS	16384
#define SPB	(BS / 512)
struct sig { uint64_t magic, nonce, idx, sum; };
#define MAGIC	0x756e6f716c656e64ULL
static char buf[64 * BS] __attribute__((aligned(4096)));

static uint64_t
sum(const struct sig *s) { return (s->magic ^ s->nonce * 31) * 0x9E3779B97F4A7C15ULL + s->idx * 0xD1342543DE82EF95ULL; }

/* every 512 bytes carries the signature, so a block is whole or not ours */
static int
isblk(const char *b, struct sig *out)
{
	for (int i = 0; i < SPB; i++) {
		struct sig s;
		memcpy(&s, b + i * 512, sizeof(s));
		if (s.magic != MAGIC || s.sum != sum(&s))
			return 0;
		if (i == 0)
			*out = s;
		else if (s.nonce != out->nonce || s.idx != out->idx)
			return 0;
	}
	return 1;
}

int
main(int c, char **v)
{
	if (c == 4 && !strcmp(v[1], "mark")) {
		uint64_t n = strtoull(v[3], 0, 0) * 64, nonce;
		int r = open("/dev/urandom", O_RDONLY), fd = open(v[2], O_RDWR | O_CREAT | O_EXCL, 0600);
		if (r < 0 || read(r, &nonce, 8) != 8 || fd < 0)
			err(1, "open");
		for (uint64_t i = 0; i < n; i++) {
			struct sig s = { MAGIC, nonce, i, 0 };
			s.sum = sum(&s);
			for (int k = 0; k < SPB; k++)
				memcpy(buf + k * 512, &s, sizeof(s));
			if (write(fd, buf, BS) != BS)
				err(1, "write");
		}
		if (fsync(fd))
			err(1, "fsync");
		printf("nonce %llx blocks %llu\n", (unsigned long long)nonce, (unsigned long long)n);
		return 0;
	}
	if (c == 8 && !strcmp(v[1], "find")) {
		/* find rawdev start nsect map nonce blocks */
		int fd = open(v[2], O_RDONLY);
		uint64_t st = strtoull(v[3], 0, 0), ns = strtoull(v[4], 0, 0), nonce = strtoull(v[6], 0, 16), n = strtoull(v[7], 0, 0), got = 0;
		uint64_t *map = calloc(n, 8);
		struct sig s;
		if (fd < 0 || map == NULL)
			err(1, "open");
		for (uint64_t o = 0; o + SPB <= ns && got < n; o += sizeof(buf) / 512) {
			ssize_t r = pread(fd, buf, sizeof(buf), (st + o) * 512);
			if (r <= 0)
				break;
			/* FFS blocks are 16 KiB aligned within the partition */
			for (int b = 0; b < r / BS; b++)
				if (isblk(buf + b * BS, &s) && s.nonce == nonce && s.idx < n) {
					if (map[s.idx])
						errx(1, "block %llu twice", (unsigned long long)s.idx);
					map[s.idx] = st + o + b * SPB;
					got++;
				}
		}
		if (got != n)
			errx(1, "found %llu of %llu", (unsigned long long)got, (unsigned long long)n);
		FILE *f = fopen(v[5], "w");
		int runs = 0;
		fprintf(f, "%s %llu\n", v[6], (unsigned long long)n);
		for (uint64_t i = 0, j; i < n; i = j, runs++) {
			for (j = i + 1; j < n && map[j] == map[j - 1] + SPB; j++)
				;
			fprintf(f, "%llu %llu\n", (unsigned long long)map[i], (unsigned long long)(j - i) * SPB);
		}
		if (fclose(f))
			err(1, "map");
		printf("%llu blocks in %d runs\n", (unsigned long long)n, runs);
		return 0;
	}
#ifdef __linux__
	if (c == 6 && !strcmp(v[1], "dm")) {
		unsigned long long start = strtoull(v[3], 0, 0);
		static char dm[1 << 20];
		struct dm_ioctl *d = (void *)dm;
		unsigned long long nonce, n, a, l;
		uint64_t idx = 0, pos = 0;
		FILE *f = fopen(v[4], "r");
		int fd = open(v[2], O_RDONLY | O_DIRECT), ctl;
		struct stat sb;
		struct dm_target_spec *t = NULL;
		size_t off = sizeof(*d);
		if (f == NULL || fd < 0 || fstat(fd, &sb) || fscanf(f, "%llx %llu", &nonce, &n) != 2)
			err(1, "open");
		while (fscanf(f, "%llu %llu", &a, &l) == 2) {
			if (a < start)
				errx(1, "sector %llu before the partition", a);
			a -= start;
			for (unsigned long long k = 0; k < l; k += SPB) {
				struct sig s;
				if (k % (sizeof(buf) / 512) == 0 && pread(fd, buf, sizeof(buf), (a + k) * 512) < (ssize_t)((l - k) * 512 < sizeof(buf) ? (l - k) * 512 : sizeof(buf)))
					err(1, "read");
				if (!isblk(buf + (k % (sizeof(buf) / 512)) * 512, &s) || s.nonce != nonce || s.idx != idx)
					errx(1, "sector %llu is NOT the file's: nothing written", a + k);
				idx++;
			}
			if (off + 128 > sizeof(dm))
				errx(1, "too many runs");
			t = (void *)(dm + off);
			t->sector_start = pos;
			t->length = l;
			strcpy(t->target_type, "linear");
			int m = sprintf((char *)(t + 1), "%u:%u %llu", major(sb.st_rdev), minor(sb.st_rdev), a) + 1;
			t->next = (sizeof(*t) + m + 7) & ~7;
			off += t->next;
			d->target_count++;
			pos += l;
		}
		if (idx != n)
			errx(1, "map has %llu of %llu blocks", (unsigned long long)idx, n);
		if ((ctl = open("/dev/mapper/control", O_RDWR)) < 0)
			err(1, "dm control");
		uint32_t cnt = d->target_count;
#define HDR(sz) (d->version[0] = 4, d->version[1] = 0, d->version[2] = 0, d->data_size = (sz), d->data_start = sizeof(*d), d->dev = 0, d->flags = 0, strcpy(d->name, v[5]))
		struct dm_ioctl one = { 0 };
		one.version[0] = 4; one.data_size = sizeof(one); one.data_start = sizeof(one); strcpy(one.name, v[5]);
		if (ioctl(ctl, DM_DEV_CREATE, &one))
			err(1, "create");
		dev_t dev = one.dev;
		HDR(sizeof(dm)); d->target_count = cnt;
		if (ioctl(ctl, DM_TABLE_LOAD, d))
			err(1, "load");
		memset(&one, 0, sizeof(one));
		one.version[0] = 4; one.data_size = sizeof(one); one.data_start = sizeof(one); strcpy(one.name, v[5]);
		if (ioctl(ctl, DM_DEV_SUSPEND, &one))
			err(1, "resume");
		char path[64];
		snprintf(path, sizeof(path), "/dev/%s", v[5]);
		unlink(path);
		if (mknod(path, S_IFBLK | 0600, dev))
			err(1, "mknod");
		printf("%s: %llu MiB in %u runs, all %llu signatures right\n", path, (unsigned long long)pos / 2048, cnt, n);
		return 0;
	}
#endif
	errx(2, "usage");
}
