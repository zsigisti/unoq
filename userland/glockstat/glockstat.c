/*
 * glockstat: print the kernel's giant-lock statistics (sysctl kern.1000,
 * see sys/sys/glockstat.h).  -r resets them first (root), -q prints one
 * summary line, -h adds the hold-time histogram.  -n 0|1 turns the
 * lock-free syscalls off or on (kern.1001, root) and prints the setting.
 */
#include <sys/types.h>
#include <sys/sysctl.h>
#include <err.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../../sys/sys/glockstat.h"

static double
us(const struct glockstat *s, uint64_t t)
{
	return (double)t * 1e6 / (double)s->gs_freq;
}

static void
fetch(struct glockstat *s, int reset)
{
	int mib[2] = { CTL_KERN, KERN_GLOCKSTAT };
	size_t len = sizeof(*s);
	int one = 1;

	if (sysctl(mib, 2, s, &len, reset ? &one : NULL,
	    reset ? sizeof(one) : 0) == -1)
		err(1, "sysctl kern.%d", KERN_GLOCKSTAT);
	if (len != sizeof(*s) || s->gs_version != GLOCKSTAT_VERSION)
		errx(1, "kernel glockstat version %u, size %zu: rebuild me",
		    s->gs_version, len);
}

static int
nolock(int set)
{
	int mib[2] = { CTL_KERN, KERN_SYSCALL_NOLOCK };
	int v;
	size_t len = sizeof(v);

	if (sysctl(mib, 2, &v, &len, set >= 0 ? &set : NULL,
	    set >= 0 ? sizeof(set) : 0) == -1)
		err(1, "sysctl kern.%d", KERN_SYSCALL_NOLOCK);
	return set >= 0 ? set : v;
}

int
main(int argc, char **argv)
{
	struct glockstat s;
	int c, reset = 0, quiet = 0, hist = 0, set = -2;

	while ((c = getopt(argc, argv, "hn:qr")) != -1) {
		switch (c) {
		case 'h': hist = 1; break;
		case 'n': set = atoi(optarg) != 0; break;
		case 'q': quiet = 1; break;
		case 'r': reset = 1; break;
		default:
			fprintf(stderr, "usage: glockstat [-hqr] [-n 0|1]\n");
			return 1;
		}
	}
	if (set != -2) {
		printf("lock-free syscalls: %s\n", nolock(set) ? "on" : "off");
		return 0;
	}
	fetch(&s, reset);
	double span = us(&s, s.gs_now - s.gs_since) / 1e6;
	if (quiet) {
		printf("glock: %.1fs acq %llu contended %llu (%.1f%%) "
		    "held %.1f%% max %.0fus spin %.0fus max %.0fus "
		    "sys locked %llu unlocked %llu intr %llu\n", span,
		    (unsigned long long)s.gs_acquire,
		    (unsigned long long)s.gs_contended,
		    s.gs_acquire ? 100.0 * s.gs_contended / s.gs_acquire : 0,
		    span > 0 ? us(&s, s.gs_hold) / 1e4 / span : 0,
		    us(&s, s.gs_hold_max), us(&s, s.gs_spin),
		    us(&s, s.gs_spin_max),
		    (unsigned long long)s.gs_sys_locked,
		    (unsigned long long)s.gs_sys_unlocked,
		    (unsigned long long)s.gs_intr);
		return 0;
	}
	printf("giant lock over %.2f s (%u cpus, counter %llu Hz)\n", span,
	    s.gs_ncpu, (unsigned long long)s.gs_freq);
	printf("  acquisitions   %llu\n", (unsigned long long)s.gs_acquire);
	printf("  contended      %llu (%.2f%%)\n",
	    (unsigned long long)s.gs_contended,
	    s.gs_acquire ? 100.0 * s.gs_contended / s.gs_acquire : 0);
	printf("  held           %.0f us total (%.1f%% of one cpu), "
	    "max %.0f us\n", us(&s, s.gs_hold),
	    span > 0 ? us(&s, s.gs_hold) / 1e4 / span : 0,
	    us(&s, s.gs_hold_max));
	printf("  spun           %.0f us total, max %.0f us\n",
	    us(&s, s.gs_spin), us(&s, s.gs_spin_max));
	printf("  syscalls       %llu under the lock, %llu without\n",
	    (unsigned long long)s.gs_sys_locked,
	    (unsigned long long)s.gs_sys_unlocked);
	if (s.gs_intr)
		printf("  IN INTERRUPT   %llu times, first from %#llx (a bug)\n",
		    (unsigned long long)s.gs_intr,
		    (unsigned long long)s.gs_intr_pc);
	printf("longest holders (one per syscall/kind, threads separately):\n");
	printf("  %10s %8s  %-20s %-16s %s\n", "max us", "count", "site",
	    "process", "tid");
	for (int i = 0; i < GLS_NTOP; i++) {
		int best = -1;
		for (int j = 0; j < GLS_NTOP; j++)	/* sort by max, desc */
			if (s.gs_top[j].gt_count && (best < 0 ||
			    s.gs_top[j].gt_max > s.gs_top[best].gt_max))
				best = j;
		if (best < 0)
			break;
		struct glockstat_top *t = &s.gs_top[best];
		printf("  %10.0f %8llu  %-20.20s %-16.16s %d\n",
		    us(&s, t->gt_max), (unsigned long long)t->gt_count,
		    t->gt_what, t->gt_comm, t->gt_tid);
		t->gt_count = 0;
	}
	if (hist) {
		printf("hold time histogram:\n");
		for (int i = 0; i < GLS_NHIST; i++)
			if (s.gs_hist[i])
				printf("  >= %10.1f us  %llu\n",
				    i ? us(&s, 1ULL << i) : 0.0,
				    (unsigned long long)s.gs_hist[i]);
	}
	return 0;
}
