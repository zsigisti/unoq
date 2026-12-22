/* btd: messages and small helpers.  MIT license, see LICENSE. */
#include <stdarg.h>
#include <stdio.h>
#include <time.h>
#include "btd.h"

int verbose;

void
blog(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	fputs("btd: ", stderr);
	vfprintf(stderr, fmt, ap);
	fputc('\n', stderr);
	va_end(ap);
}

void
bdbg(const char *fmt, ...)
{
	va_list ap;

	if (!verbose)
		return;
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	fputc('\n', stderr);
	va_end(ap);
}

void
bdump(const char *what, const uint8_t *p, size_t n)
{
	if (verbose < 2)
		return;
	fprintf(stderr, "%8lld %s", (long long)now_ms() % 10000000, what);
	for (size_t i = 0; i < n; i++)
		fprintf(stderr, " %02x", p[i]);
	fputc('\n', stderr);
}

const char *
addr_str(const bdaddr_t *a)
{
	static char s[4][18];
	static int n;

	n = (n + 1) & 3;
	snprintf(s[n], sizeof(s[n]), "%02x:%02x:%02x:%02x:%02x:%02x", a->b[5],
	    a->b[4], a->b[3], a->b[2], a->b[1], a->b[0]);
	return s[n];
}

int64_t
now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}
