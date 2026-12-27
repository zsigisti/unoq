/*
 * intrload [seconds [command]]: what each CPU did meanwhile, and how long
 * each device's interrupt handler ran.  CPU 0 takes them all.
 */
#include <sys/types.h>
#include <sys/param.h>
#include <sys/sched.h>
#include <sys/sysctl.h>
#include "../../sys/sys/unoq_sysctl.h"
#include <err.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define NIRQ	64
#define NCPU	16

struct sample {
	struct timespec	at;
	int		nirq, ncpu;
	struct intrload	irq[NIRQ];
	struct cpustats	cpu[NCPU];
};

static void
take(struct sample *s)
{
	int mib[3] = { CTL_KERN, KERN_INTRLOAD, 0 };
	size_t len = sizeof(s->irq);

	clock_gettime(CLOCK_MONOTONIC, &s->at);
	if (sysctl(mib, 2, s->irq, &len, NULL, 0) == -1)
		err(1, "kern.intrload");
	s->nirq = (int)(len / sizeof(s->irq[0]));
	mib[1] = KERN_CPUSTATS;
	for (s->ncpu = 0; s->ncpu < NCPU; s->ncpu++) {
		mib[2] = s->ncpu;
		len = sizeof(s->cpu[0]);
		if (sysctl(mib, 3, &s->cpu[s->ncpu], &len, NULL, 0) == -1)
			break;
	}
}

int
main(int argc, char **argv)
{
	static struct sample a, b;
	int secs = argc > 1 ? atoi(argv[1]) : 1;
	double t;

	take(&a);
	if (argc > 2)
		system(argv[2]);
	else
		sleep((unsigned)secs);
	take(&b);
	t = (double)(b.at.tv_sec - a.at.tv_sec) +
	    (double)(b.at.tv_nsec - a.at.tv_nsec) / 1e9;
	printf("%.2f s   user   sys  intr  idle\n", t);
	for (int c = 0; c < b.ncpu; c++) {
		uint64_t d[CPUSTATES], sum = 0;

		for (int i = 0; i < CPUSTATES; i++)
			sum += d[i] = b.cpu[c].cs_time[i] - a.cpu[c].cs_time[i];
		if (sum == 0)
			sum = 1;
		printf("cpu%d    %5.1f %5.1f %5.1f %5.1f %%\n", c,
		    100.0 * (double)(d[CP_USER] + d[CP_NICE]) / (double)sum,
		    100.0 * (double)(d[CP_SYS] + d[CP_SPIN]) / (double)sum,
		    100.0 * (double)d[CP_INTR] / (double)sum,
		    100.0 * (double)d[CP_IDLE] / (double)sum);
	}
	for (int i = 0; i < b.nirq && i < a.nirq; i++) {
		uint64_t n = b.irq[i].il_count - a.irq[i].il_count;
		double ns = (double)(b.irq[i].il_ns - a.irq[i].il_ns);

		if (n != 0)
			printf("%-10s irq%-4d %8llu, %6.1f us each, "
			    "%5.1f %% of CPU 0\n", b.irq[i].il_name,
			    b.irq[i].il_irq,
			    (unsigned long long)n, ns / 1e3 / (double)n,
			    ns / 1e7 / t);
	}
	return 0;
}
