/*
 * Kernel printf.  Output goes to every registered console and to the
 * message buffer (see kern_msgbuf.c), so it is visible over the RAM log
 * even with no UART attached.
 *
 * Every line starts with the seconds since the kernel started, as on Linux:
 * "[    1.234567] ".  What programs write to the console gets none.
 */
#include <sys/systm.h>
#include <sys/msgbuf.h>
#include <sys/crash.h>
#include <machine/cpu.h>
#include <machine/cpufunc.h>

#define MAXCONS	4
static struct consdev	*cons[MAXCONS];
static int		 ncons;
static volatile int	 prf_lock;

void
cn_register(struct consdev *cn)
{
	if (ncons < MAXCONS)
		cons[ncons++] = cn;
}

/*
 * /dev/klog's ring: what the kernel printed, without the terminal output that
 * the message buffer also holds.  The counters run freely; a reader that falls
 * behind loses the oldest text.
 */
static char		klog_buf[32768];
static uint32_t		klog_w, klog_r;		/* prf_lock */

static uint64_t
prf_enter(void)
{
	uint64_t daif = intr_disable();

	while (__atomic_exchange_n(&prf_lock, 1, __ATOMIC_ACQUIRE))
		;
	return daif;
}

static void
prf_leave(uint64_t daif)
{
	__atomic_store_n(&prf_lock, 0, __ATOMIC_RELEASE);
	intr_restore(daif);
}

size_t
klog_read(char *buf, size_t len)
{
	uint64_t daif = prf_enter();
	size_t n;

	for (n = 0; n < len && klog_r != klog_w; n++)
		buf[n] = klog_buf[klog_r++ % sizeof(klog_buf)];
	prf_leave(daif);
	return n;
}

size_t
klog_avail(void)
{
	return klog_w - klog_r;
}

static void
cnputc_raw(int c)
{
	msgbuf_putc(c);
	klog_buf[klog_w++ % sizeof(klog_buf)] = c;
	if (klog_w - klog_r > sizeof(klog_buf))
		klog_r = klog_w - sizeof(klog_buf);
	for (int i = 0; i < ncons; i++) {
		if (c == '\n')
			cons[i]->cn_putc(cons[i]->cn_arg, '\r');
		cons[i]->cn_putc(cons[i]->cn_arg, c);
	}
}

/* Terminal output: no newline translation (the tty does OPOST). */
void
cnputc_tty(int c)
{
	uint64_t daif = intr_disable();

	while (__atomic_exchange_n(&prf_lock, 1, __ATOMIC_ACQUIRE))
		;
	if (c != '\r')
		msgbuf_putc(c);
	for (int i = 0; i < ncons; i++)
		cons[i]->cn_putc(cons[i]->cn_arg, c);
	__atomic_store_n(&prf_lock, 0, __ATOMIC_RELEASE);
	intr_restore(daif);
}

void
cnputc(int c)
{
	cnputc_raw(c);
}

int
cngetc(void)
{
	for (int i = 0; i < ncons; i++) {
		if (cons[i]->cn_getc) {
			int c = cons[i]->cn_getc(cons[i]->cn_arg);
			if (c >= 0)
				return c;
		}
	}
	return -1;
}

struct sink {
	char	*buf;		/* NULL: console */
	size_t	 len, pos;
};

static void	prf_stamp(void);
static int	prf_bol = 1;	/* the next character starts a line; prf_lock */

static void
put(struct sink *s, char c)
{
	if (s->buf == NULL) {
		if (prf_bol && c != '\n')
			prf_stamp();
		prf_bol = c == '\n';
		cnputc_raw(c);
	} else if (s->pos + 1 < s->len)
		s->buf[s->pos] = c;
	s->pos++;
}

static void
putnum(struct sink *s, uint64_t v, int base, int neg, int width, char pad,
    int upper)
{
	char tmp[24];
	const char *dig = upper ? "0123456789ABCDEF" : "0123456789abcdef";
	int n = 0;

	do {
		tmp[n++] = dig[v % base];
		v /= base;
	} while (v);
	if (neg)
		tmp[n++] = '-';
	if (neg && pad == '0') {
		/* sign before zero padding */
		put(s, '-');
		n--;
		width--;
	}
	for (int i = n; i < width; i++)
		put(s, pad);
	while (n)
		put(s, tmp[--n]);
}

/*
 * Straight from the ARM counter: it takes no lock and runs before
 * agtimer_init() does.
 */
static void
prf_stamp(void)
{
	static uint64_t start;
	uint64_t now = READ_SPECIALREG(cntvct_el0);
	uint64_t freq = READ_SPECIALREG(cntfrq_el0);
	struct sink s = { NULL, 0, 0 };

	prf_bol = 0;		/* put() comes back here otherwise */
	if (start == 0)
		start = now;
	if (freq == 0)
		freq = 1;
	now -= start;
	put(&s, '[');
	putnum(&s, now / freq, 10, 0, 5, ' ', 0);
	put(&s, '.');
	putnum(&s, now % freq * 1000000 / freq, 10, 0, 6, '0', 0);
	put(&s, ']');
	put(&s, ' ');
}

static int
kvprintf(struct sink *s, const char *fmt, va_list ap)
{
	for (; *fmt; fmt++) {
		if (*fmt != '%') {
			put(s, *fmt);
			continue;
		}
		fmt++;
		char pad = ' ';
		int width = 0, lng = 0, left = 0, alt = 0;
		for (;; fmt++) {
			if (*fmt == '-')
				left = 1;
			else if (*fmt == '#')
				alt = 1;
			else
				break;
		}
		if (*fmt == '0') {
			pad = '0';
			fmt++;
		}
		while (*fmt >= '0' && *fmt <= '9')
			width = width * 10 + (*fmt++ - '0');
		while (*fmt == 'l' || *fmt == 'z' || *fmt == 'j' ||
		    *fmt == 't' || *fmt == 'q') {
			lng = 1;
			fmt++;
		}
		while (*fmt == 'h')
			fmt++;
		switch (*fmt) {
		case 'd': case 'i': {
			int64_t v = lng ? va_arg(ap, int64_t) : va_arg(ap, int);
			putnum(s, v < 0 ? -(uint64_t)v : (uint64_t)v, 10, v < 0,
			    width, pad, 0);
			break;
		}
		case 'u':
			putnum(s, lng ? va_arg(ap, uint64_t) :
			    va_arg(ap, unsigned), 10, 0, width, pad, 0);
			break;
		case 'x': case 'X':
			if (alt) {
				put(s, '0');
				put(s, 'x');
			}
			putnum(s, lng ? va_arg(ap, uint64_t) :
			    va_arg(ap, unsigned), 16, 0, width, pad,
			    *fmt == 'X');
			break;
		case 'o':
			putnum(s, lng ? va_arg(ap, uint64_t) :
			    va_arg(ap, unsigned), 8, 0, width, pad, 0);
			break;
		case 'p':
			put(s, '0');
			put(s, 'x');
			putnum(s, (uintptr_t)va_arg(ap, void *), 16, 0, width,
			    pad, 0);
			break;
		case 'c':
			put(s, (char)va_arg(ap, int));
			break;
		case 's': {
			const char *str = va_arg(ap, const char *);
			int len;
			if (str == NULL)
				str = "(null)";
			len = (int)strlen(str);
			if (!left)
				for (int i = len; i < width; i++)
					put(s, ' ');
			while (*str)
				put(s, *str++);
			if (left)
				for (int i = len; i < width; i++)
					put(s, ' ');
			break;
		}
		case '%':
			put(s, '%');
			break;
		default:
			put(s, '%');
			put(s, *fmt);
			break;
		}
	}
	return (int)s->pos;
}

int
vprintf(const char *fmt, va_list ap)
{
	struct sink s = { NULL, 0, 0 };
	uint64_t daif = intr_disable();
	int r;

	while (__atomic_exchange_n(&prf_lock, 1, __ATOMIC_ACQUIRE))
		;
	r = kvprintf(&s, fmt, ap);
	__atomic_store_n(&prf_lock, 0, __ATOMIC_RELEASE);
	intr_restore(daif);
	return r;
}

int
printf(const char *fmt, ...)
{
	va_list ap;
	int r;

	va_start(ap, fmt);
	r = vprintf(fmt, ap);
	va_end(ap);
	return r;
}

int
vsnprintf(char *buf, size_t len, const char *fmt, va_list ap)
{
	struct sink s = { buf, len, 0 };
	int r = kvprintf(&s, fmt, ap);

	if (len)
		buf[s.pos < len ? s.pos : len - 1] = 0;
	return r;
}

int
snprintf(char *buf, size_t len, const char *fmt, ...)
{
	va_list ap;
	int r;

	va_start(ap, fmt);
	r = vsnprintf(buf, len, fmt, ap);
	va_end(ap);
	return r;
}

static int panicking;

void
panic(const char *fmt, ...)
{
	va_list ap;

	intr_disable();
	{
		extern int cons_polled;
		cons_polled = 1;	/* no more ticks: write through */
	}
	printf("\npanic: ");
	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
	printf("\n");
	if (panicking++ == 0) {
		uint64_t *fp = __builtin_frame_address(0);
		vaddr_t lo = (vaddr_t)fp;

		/* return addresses, up this stack only (llvm-symbolizer -e kernel.elf names them) */
		printf("trace:");
		for (int i = 0; i < 24 && (vaddr_t)fp >= lo &&
		    (vaddr_t)fp < lo + 16384 && ((vaddr_t)fp & 7) == 0; i++) {
			printf(" %#llx", (unsigned long long)fp[1]);
			if (fp[0] <= (vaddr_t)fp)
				break;
			fp = (uint64_t *)fp[0];
		}
		printf("\n");
		cpu_stop_others();
		crash_dump();
	}
	panic_halt();
}
