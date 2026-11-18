/*
 * Kernel message buffer.
 *
 * Starts in a static ring.  When the command line names a RAM region
 * (msgbuf=ADDR,SIZE) the ring moves there, in the exact layout of Linux's
 * ramoops console zone ("DBGC" header + circular data).  After a reset back
 * into Debian, booting it with matching ramoops.* parameters exposes our log
 * as /sys/fs/pstore/console-ramoops-0.  That is the debug channel when no
 * UART is wired.
 */
#include <sys/systm.h>
#include <sys/msgbuf.h>
#include <machine/bootinfo.h>
#include <machine/cpufunc.h>

#define PRAM_SIG	0x43474244	/* "DBGC" */

struct pram_hdr {
	uint32_t	sig;
	uint32_t	start;		/* next write offset */
	uint32_t	size;		/* valid bytes */
	uint8_t		data[];
};

static char	early_buf[16384];
static struct {
	char		*data;
	uint32_t	 cap;
	uint32_t	 start, size;
	struct pram_hdr	*pram;		/* non-NULL once persistent */
} mb = { early_buf, sizeof(early_buf), 0, 0, NULL };

void
msgbuf_putc(int c)
{
	mb.data[mb.start] = (char)c;
	if (mb.pram)
		dcache_wb_poc((vaddr_t)&mb.data[mb.start], 1);
	mb.start = (mb.start + 1) % mb.cap;
	if (mb.size < mb.cap)
		mb.size++;
	if (mb.pram) {
		mb.pram->start = mb.start;
		mb.pram->size = mb.size;
		dcache_wb_poc((vaddr_t)mb.pram, sizeof(*mb.pram));
	}
}

size_t
msgbuf_len(void)
{
	return mb.size;
}

/* Copy out up to len bytes starting at logical offset off (0 = oldest). */
size_t
msgbuf_read(char *buf, size_t off, size_t len)
{
	size_t first = (mb.size < mb.cap) ? 0 : mb.start, n = 0;

	while (n < len && off + n < mb.size) {
		buf[n] = mb.data[(first + off + n) % mb.cap];
		n++;
	}
	return n;
}

void
msgbuf_persist(paddr_t pa, size_t len)
{
	struct pram_hdr *h = (struct pram_hdr *)PHYS_TO_DMAP(pa);
	uint32_t cap = (uint32_t)(len - sizeof(*h));
	/* static: the 16 KiB boot stack cannot hold a copy of early_buf */
	static char saved[sizeof(early_buf)];
	size_t n = msgbuf_read(saved, 0, sizeof(saved));
	uint64_t s = intr_disable();

	h->sig = PRAM_SIG;
	h->start = 0;
	h->size = 0;
	mb.pram = h;
	mb.data = (char *)h->data;
	mb.cap = cap;
	mb.start = mb.size = 0;
	for (size_t i = 0; i < n; i++)
		msgbuf_putc(saved[i]);
	dcache_wb_poc((vaddr_t)h, sizeof(*h));
	intr_restore(s);
}
