/*
 * Kernel memory accounting report, for finding leaks (docs/leak-audit.md).
 *
 * memstat_report() writes a line-oriented text snapshot: free pages,
 * malloc totals and bucket slabs, the buffer cache, process counts,
 * every pool, and (with MEMSTAT_SITES) each malloc call site with live
 * allocations and of each caller of the page allocator.  Userland reads it with kmemstat(8) through the
 * unoq-private sysctl kern.memstat (KERN_UNOQ_MEMSTAT); the boot option
 * memstat=<seconds> logs a one-line summary to the console that often.
 * Call-site addresses are kernel text addresses: tools/kmemsym.sh turns
 * them into function names with the matching kernel.elf.
 */
#include <sys/systm.h>
#include <sys/malloc.h>
#include <sys/proc.h>
#include <sys/pool.h>
#include <sys/buf.h>
#include <sys/memstat.h>
#include <uvm/uvm_page.h>

#define MAXSITES	1024
#define MAXPSITES	128

struct out {
	char	*buf;
	size_t	 len, off;
};

static void
put(struct out *o, const char *fmt, ...)
{
	va_list ap;
	int n;

	if (o->off >= o->len)
		return;
	va_start(ap, fmt);
	n = vsnprintf(o->buf + o->off, o->len - o->off, fmt, ap);
	va_end(ap);
	if (n > 0)
		o->off += (size_t)n < o->len - o->off ? (size_t)n :
		    o->len - o->off - 1;
}

static struct out *pool_out;

static void
pool_line(const struct pool *pp)
{
	put(pool_out, "pool %s size %zu inuse %u free %u slabs %u slabsize %zu"
	    " gets %lu puts %lu fails %lu\n",
	    pp->pr_wchan ? pp->pr_wchan : "?", pp->pr_size, pp->pr_nout,
	    pp->pr_nitems, pp->pr_npages, pp->pr_pgsize, pp->pr_nget,
	    pp->pr_nput, pp->pr_nfail);
}

/* the report into buf (NUL-terminated); returns its length */
size_t
memstat_report(char *buf, size_t len, int flags)
{
	struct out o = { buf, len, 0 };
	struct malloc_stats ms;
	size_t total, nfree, carved = 0;
	extern int nprocs;

	if (len == 0)
		return 0;
	buf[0] = 0;
	uvm_page_stats(&total, &nfree);
	put(&o, "pages total %zu free %zu pagesize %d\n", total, nfree,
	    PAGE_SIZE);

	malloc_stats(&ms);
	for (int i = 0; i < MALLOC_NBUCKETS; i++)
		carved += ms.mst_bucket[i].mb_pages;
	put(&o, "malloc inuse %zu large %zu largebytes %zu slabpages %zu"
	    " sites %u\n", ms.mst_inuse, ms.mst_large_count,
	    ms.mst_large_bytes, carved, ms.mst_nsites);
	for (int i = 0; i < MALLOC_NBUCKETS; i++)
		put(&o, "bucket %zu pages %zu free %zu\n",
		    ms.mst_bucket[i].mb_size, ms.mst_bucket[i].mb_pages,
		    ms.mst_bucket[i].mb_free);

	if (o.off < o.len)
		o.off += buf_stats(o.buf + o.off, o.len - o.off);
	if (o.off >= o.len)
		o.off = o.len - 1;
	put(&o, "procs %d\n", nprocs);

	pool_out = &o;
	pool_stats(pool_line);
	pool_out = NULL;

	if (flags & MEMSTAT_SITES) {
		struct malloc_site *s = malloc(MAXSITES * sizeof(*s), M_TEMP,
		    M_WAITOK);
		int n = malloc_sites(s, MAXSITES, flags & MEMSTAT_ALLSITES);

		for (int i = 0; i < n; i++)
			put(&o, "site %#lx count %zu bytes %zu peak %zu"
			    " calls %zu\n", (unsigned long)s[i].ms_ra,
			    s[i].ms_count, s[i].ms_bytes, s[i].ms_peak,
			    s[i].ms_calls);
		free(s, M_TEMP, MAXSITES * sizeof(*s));

		/* pages taken past malloc and the pools show up only here */
		struct page_site *ps = malloc(MAXPSITES * sizeof(*ps), M_TEMP,
		    M_WAITOK);
		n = uvm_page_sites(ps, MAXPSITES);
		for (int i = 0; i < n; i++)
			put(&o, "pagesite %#lx pages %zu\n",
			    (unsigned long)ps[i].ps_ra, ps[i].ps_pages);
		free(ps, M_TEMP, MAXPSITES * sizeof(*ps));
	}
	return o.off;
}

/* one line for the console log */
static void
memstat_line(void)
{
	struct malloc_stats ms;
	size_t total, nfree, carved = 0;
	extern int nprocs;

	uvm_page_stats(&total, &nfree);
	malloc_stats(&ms);
	for (int i = 0; i < MALLOC_NBUCKETS; i++)
		carved += ms.mst_bucket[i].mb_pages;
	printf("memstat: free %zu/%zu pages, malloc %zu KiB + %zu KiB large"
	    " (%zu slab pages), %d procs\n", nfree, total,
	    ms.mst_inuse / 1024, ms.mst_large_bytes / 1024, carved, nprocs);
}

static int memstat_secs;

static void
memstat_thread(void *arg)
{
	(void)arg;
	for (;;) {
		memstat_line();
		tsleep(&memstat_secs, 0, "memstat", memstat_secs * hz);
	}
}

/* boot option memstat=<seconds>: log a summary line that often */
void
memstat_start(void)
{
	const char *v = cmdline_get("memstat");

	if (v == NULL)
		return;
	memstat_secs = 0;
	for (; *v >= '0' && *v <= '9'; v++)
		memstat_secs = memstat_secs * 10 + (*v - '0');
	if (memstat_secs <= 0)
		memstat_secs = 60;
	kthread_create(memstat_thread, NULL, "memstat");
}
