#ifndef _SYS_SYSTM_H_
#define _SYS_SYSTM_H_
#include <sys/types.h>
#include <sys/param.h>
#include <sys/stdarg.h>

int	printf(const char *, ...) __attribute__((format(printf, 1, 2)));
int	snprintf(char *, size_t, const char *, ...)
	    __attribute__((format(printf, 3, 4)));
int	vsnprintf(char *, size_t, const char *, va_list);
int	vprintf(const char *, va_list);
void	panic(const char *, ...) __attribute__((noreturn, format(printf, 1, 2)));
#define KASSERT(e) do { if (__predict_false(!(e))) \
	panic("assertion \"%s\" failed: %s:%d", #e, __FILE__, __LINE__); } while (0)

void	*memcpy(void *, const void *, size_t);
void	*memmove(void *, const void *, size_t);
void	*memset(void *, int, size_t);
int	memcmp(const void *, const void *, size_t);
size_t	strlen(const char *);
size_t	strnlen(const char *, size_t);
int	strcmp(const char *, const char *);
int	strncmp(const char *, const char *, size_t);
char	*strchr(const char *, int);
char	*strrchr(const char *, int);
size_t	strlcpy(char *, const char *, size_t);
size_t	strlcat(char *, const char *, size_t);
long	strtol(const char *, char **, int);
unsigned long strtoul(const char *, char **, int);
#define bzero(p, n)	memset((p), 0, (n))
#define bcopy(s, d, n)	memmove((d), (s), (n))

struct uio;
int	copyin(const void *, void *, size_t);
int	copyout(const void *, void *, size_t);
int	copyinstr(const void *, void *, size_t, size_t *);
int	copyoutstr(const void *, void *, size_t, size_t *);
int	uiomove(void *, size_t, struct uio *);
const char *cmdline_get(const char *);

/* console */
void	cnputc(int);
void	cnputc_tty(int);
int	cngetc(void);		/* -1 if none */
struct consdev {
	const char *cn_name;
	void	(*cn_putc)(void *, int);
	int	(*cn_getc)(void *);
	void	*cn_arg;
};
void	cn_register(struct consdev *);

extern int	ncpus;
extern volatile uint64_t ticks;
extern int	hz;

void	delay(unsigned usec);
uint64_t nsecuptime(void);
#define INFSLP	UINT64_MAX	/* *sleep_nsec: no timeout */
#endif
