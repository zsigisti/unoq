/*
 * faultbench [MiB] [-n]: where a page fault's time goes.  Touches every
 * page of a fresh anonymous mapping with the kernel's fault profile on
 * (sysctl kern.1003, root) and prints, per fault, the time measured in
 * user mode and the kernel's phases.  User time minus uvm_fault is the
 * exception entry/exit and the trap code around it.  -n also runs with
 * the map-lookup hint off (profile mode 2) to show what it saves.
 * Best of 3 runs each.
 */
#include <sys/types.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define KERN_FAULTPROF	1003
struct faultprof {
	uint64_t fp_on, fp_freq, fp_faults, fp_zfod, fp_total, fp_lock,
	    fp_lookup, fp_walked, fp_alloc, fp_zero, fp_enter, fp_faruns,
	    fp_famaps;
};

static int
prof(int on, struct faultprof *fp)
{
	int mib[2] = { 1 /* CTL_KERN */, KERN_FAULTPROF };
	size_t len = sizeof(*fp);
	return sysctl(mib, 2, fp, &len, &on, sizeof(on));
}

static double
now(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1e9 + ts.tv_nsec;
}

static void
run(size_t mib, int mode)
{
	struct faultprof fp, best;
	double bestns = 1e18;
	size_t len = mib << 20, pg = 4096;

	for (int r = 0; r < 3; r++) {
		/* extra mappings, so a list walk has something to walk */
		void *pad[32];
		for (int i = 0; i < 32; i++)
			pad[i] = mmap(NULL, pg, PROT_READ,
			    MAP_PRIVATE | MAP_ANON, -1, 0);
		char *p = mmap(NULL, len, PROT_READ | PROT_WRITE,
		    MAP_PRIVATE | MAP_ANON, -1, 0);
		if (p == MAP_FAILED || prof(mode, &fp) != 0) {
			perror("faultbench");
			exit(1);
		}
		double t0 = now();
		for (size_t o = 0; o < len; o += pg)
			p[o] = 1;
		double t1 = now();
		prof(0, &fp);		/* read the counters, then reset/off */
		double ns = (t1 - t0) / (len / pg);
		if (ns < bestns) {
			bestns = ns;
			best = fp;
		}
		munmap(p, len);
		for (int i = 0; i < 32; i++)
			munmap(pad[i], pg);
	}
	double tick = 1e9 / (double)best.fp_freq;
	double n = best.fp_faults ? (double)best.fp_faults : 1;
#define PER(x) ((double)best.x * tick / n)
	printf("%s: %zu MiB, %llu faults (%llu zero-fill)\n",
	    mode == 2 ? "hint off" : "hint on", mib,
	    (unsigned long long)best.fp_faults,
	    (unsigned long long)best.fp_zfod);
	printf("  user-measured per fault   %7.0f ns\n", bestns);
	printf("  trap entry/exit + rest    %7.0f ns\n",
	    bestns - PER(fp_total));
	printf("  uvm_fault total           %7.0f ns\n", PER(fp_total));
	printf("    address-space lock      %7.0f ns\n", PER(fp_lock));
	printf("    map lookup              %7.0f ns  (%.1f entries walked)\n",
	    PER(fp_lookup), (double)best.fp_walked / n);
	printf("    page alloc              %7.0f ns\n",
	    PER(fp_alloc) - PER(fp_zero));
	printf("    zeroing 4 KiB           %7.0f ns\n", PER(fp_zero));
	printf("    pmap_enter              %7.0f ns\n", PER(fp_enter));
	printf("    other                   %7.0f ns\n", PER(fp_total) -
	    PER(fp_lock) - PER(fp_lookup) - PER(fp_alloc) - PER(fp_enter));
}

int
main(int argc, char **argv)
{
	size_t mib = 64;
	int nohint = 0;

	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "-n") == 0)
			nohint = 1;
		else
			mib = strtoul(argv[i], NULL, 10);
	}
	run(mib, 1);
	if (nohint)
		run(mib, 2);
	return 0;
}
