/*
 * waitstat: how long threads waited for a CPU and for locks.
 *
 *	waitstat [-n N]			since the start
 *	waitstat [-n N] command ...	while the command ran, all programs
 *
 * Shows the N places (default 12) where the most time went.  Spin locks and
 * mutexes are shown by the kernel address that waited: on the build host,
 * `tools/ksym.py < saved output` names those.
 */
#include <sys/types.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <err.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "../../sys/sys/waitstat.h"

static struct waitinfo old, cur;

static void
get(struct waitinfo *w)
{
	int mib[2] = { CTL_KERN, KERN_WAITSTAT };
	size_t len = sizeof(*w);

	if (sysctl(mib, 2, w, &len, NULL, 0) == -1)
		err(1, "sysctl kern.1006");
}

static int
bytime(const void *a, const void *b)
{
	const struct waitsite *x = a, *y = b;

	return x->ws_ns < y->ws_ns ? 1 : -(x->ws_ns > y->ws_ns);
}

/* cur -= old; the longest wait can't be told apart and stays the total one */
static void
since(void)
{
	cur.wi_woken -= old.wi_woken;
	cur.wi_ns -= old.wi_ns;
	cur.wi_lost -= old.wi_lost;
	for (int i = 0; i < WS_NHIST; i++)
		cur.wi_hist[i] -= old.wi_hist[i];
	for (int i = 0; i < WS_NSITE && cur.wi_site[i].ws_kind; i++) {
		struct waitsite *s = &cur.wi_site[i];

		for (int j = 0; j < WS_NSITE && old.wi_site[j].ws_kind; j++) {
			struct waitsite *o = &old.wi_site[j];

			if (o->ws_kind == s->ws_kind &&
			    o->ws_addr == s->ws_addr &&
			    strcmp(o->ws_name, s->ws_name) == 0) {
				s->ws_count -= o->ws_count;
				s->ws_ns -= o->ws_ns;
				break;
			}
		}
	}
}

/* the wait that a share p of all woken threads stayed under, in us */
static double
quantile(double p)
{
	double seen = 0, want = p * cur.wi_woken;

	for (int i = 0; i < WS_NHIST; i++)
		if ((seen += cur.wi_hist[i]) >= want)
			return (double)(1UL << i);
	return 0;
}

int
main(int argc, char **argv)
{
	static const char *kinds[] = { "?", "spin", "mutex", "rwlock", "srwlock" };
	struct timespec a, b;
	const char *e = NULL;
	int ch, top = 12, st = 0;

	while ((ch = getopt(argc, argv, "+n:")) != -1)
		switch (ch) {
		case 'n':
			top = strtonum(optarg, 0, WS_NSITE, &e);
			if (e != NULL)
				errx(1, "-n %s: %s", optarg, e);
			break;
		default:
			fprintf(stderr, "usage: waitstat [-n N] [command ...]\n");
			return 1;
		}
	argc -= optind;
	argv += optind;
	if (argc > 0) {
		pid_t pid;

		get(&old);
		clock_gettime(CLOCK_MONOTONIC, &a);
		if ((pid = fork()) == -1)
			err(1, "fork");
		if (pid == 0) {
			execvp(argv[0], argv);
			err(127, "%s", argv[0]);
		}
		waitpid(pid, &st, 0);
		clock_gettime(CLOCK_MONOTONIC, &b);
	}
	get(&cur);
	if (argc > 0) {
		since();
		printf("%.3f s\n", b.tv_sec - a.tv_sec +
		    (b.tv_nsec - a.tv_nsec) / 1e9);
	}
	printf("woken threads: %llu, waited %.3f ms for a CPU in total\n",
	    (unsigned long long)cur.wi_woken, cur.wi_ns / 1e6);
	if (cur.wi_woken > 0)
		printf("  %.1f us on average; half under %.0f us, 99 %% under "
		    "%.0f us; longest since the start %.0f us\n",
		    cur.wi_ns / 1e3 / cur.wi_woken, quantile(.5),
		    quantile(.99), cur.wi_max / 1e3);
	qsort(cur.wi_site, WS_NSITE, sizeof(cur.wi_site[0]), bytime);
	printf("%-8s %9s %11s %9s %11s  %s\n", "lock", "waits", "total ms",
	    "avg us", "longest us", "where");
	for (int i = 0; i < top && i < WS_NSITE; i++) {
		struct waitsite *s = &cur.wi_site[i];

		if (s->ws_kind == 0 || s->ws_count == 0)
			break;
		printf("%-8s %9llu %11.3f %9.1f %11.1f  ",
		    kinds[s->ws_kind <= WS_SRWLOCK ? s->ws_kind : 0],
		    (unsigned long long)s->ws_count, s->ws_ns / 1e6,
		    s->ws_ns / 1e3 / s->ws_count, s->ws_max / 1e3);
		if (s->ws_addr != 0)
			printf("%#llx\n", (unsigned long long)s->ws_addr);
		else
			printf("%s\n", s->ws_name);
	}
	if (cur.wi_lost > 0)
		printf("%llu waits at places the table had no room for\n",
		    (unsigned long long)cur.wi_lost);
	return WIFEXITED(st) ? WEXITSTATUS(st) : 1;
}
