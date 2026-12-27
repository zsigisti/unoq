/*
 * Wait statistics (sys/waitstat.h).  Only somebody who has waited comes
 * here, so a lock that is free costs nothing extra.  Each CPU has a table
 * of its own and fills it with interrupts off: no lock, no shared line.
 */
#include <sys/systm.h>
#include <sys/lock.h>
#include <sys/waitstat.h>
#include <machine/cpu.h>
#include <machine/cpufunc.h>

extern uint64_t	cnt_mult;
extern int	cnt_shift;

#define NSITE	128		/* a power of two */

/* times in counter ticks; a key is a kernel address or a lock's name */
static struct cpu_wait {
	struct {
		const void	*key;
		int		kind;
		uint64_t	count, sum, max;
	} site[NSITE];
	uint64_t	lost;
	uint64_t	woken, sum, max, hist[WS_NHIST];
} cpu_wait[MAXCPUS];

static uint64_t
ns(uint64_t cnt)
{
	return (uint64_t)(((unsigned __int128)cnt * cnt_mult) >> cnt_shift);
}

/* The caller waited for a lock from since (cntvct) until now. */
void
waitstat_lock(int kind, const void *key, uint64_t since)
{
	uint64_t t = READ_SPECIALREG(cntvct_el0) - since;
	uint64_t daif = intr_disable();
	struct cpu_wait *w = &cpu_wait[cpu_number()];
	unsigned h = (unsigned)((uintptr_t)key >> 2) * 2654435761U >> 25;

	for (int i = 0; i < 16; i++, h++) {
		__typeof__(&w->site[0]) s = &w->site[h % NSITE];

		if (s->key == NULL) {
			s->kind = kind;
			__atomic_store_n(&s->key, key, __ATOMIC_RELEASE);
		} else if (s->key != key || s->kind != kind)
			continue;
		s->count++;
		s->sum += t;
		if (t > s->max)
			s->max = t;
		intr_restore(daif);
		return;
	}
	w->lost++;
	intr_restore(daif);
}

/* A thread made runnable at since gets this CPU now; sched_lock held. */
void
waitstat_woken(uint64_t since, uint64_t now)
{
	struct cpu_wait *w = &cpu_wait[cpu_number()];
	uint64_t t = now - since, us;
	int i = 0;

	w->woken++;
	w->sum += t;
	if (t > w->max)
		w->max = t;
	for (us = ns(t) / 1000; us != 0 && i < WS_NHIST - 1; us >>= 1)
		i++;
	w->hist[i]++;
}

/* All CPUs' tables as one.  Returns the number of places. */
int
waitstat_get(struct waitinfo *wi)
{
	int n = 0;

	memset(wi, 0, sizeof(*wi));
	for (int c = 0; c < ncpus; c++) {
		struct cpu_wait *w = &cpu_wait[c];

		wi->wi_woken += w->woken;
		wi->wi_ns += ns(w->sum);
		wi->wi_max = MAX(wi->wi_max, ns(w->max));
		wi->wi_lost += w->lost;
		for (int i = 0; i < WS_NHIST; i++)
			wi->wi_hist[i] += w->hist[i];
		for (int i = 0; i < NSITE; i++) {
			const void *key = __atomic_load_n(&w->site[i].key,
			    __ATOMIC_ACQUIRE);
			struct waitsite *s;
			int kind, sleeps, j;

			if (key == NULL)
				continue;
			kind = w->site[i].kind;
			sleeps = kind == WS_RWLOCK || kind == WS_SRWLOCK;
			for (j = 0; j < n; j++) {
				s = &wi->wi_site[j];
				if (s->ws_kind == (uint32_t)kind && (sleeps ?
				    strncmp(s->ws_name, key,
				    sizeof(s->ws_name) - 1) == 0 :
				    s->ws_addr == (uint64_t)key))
					break;
			}
			if (j == WS_NSITE) {
				wi->wi_lost += w->site[i].count;
				continue;
			}
			s = &wi->wi_site[j];
			if (j == n) {
				n++;
				s->ws_kind = kind;
				if (sleeps)
					strlcpy(s->ws_name, key,
					    sizeof(s->ws_name));
				else
					s->ws_addr = (uint64_t)key;
			}
			s->ws_count += w->site[i].count;
			s->ws_ns += ns(w->site[i].sum);
			s->ws_max = MAX(s->ws_max, ns(w->site[i].max));
		}
	}
	return n;
}

/* spin_lock() found the lock taken; interrupts are off. */
void
spin_lock_wait(struct spinlock *l)
{
	uint64_t since = READ_SPECIALREG(cntvct_el0);

	do {
		while (l->locked)
			__asm volatile("yield");
	} while (__atomic_exchange_n(&l->locked, 1, __ATOMIC_ACQUIRE));
	waitstat_lock(WS_SPIN, __builtin_return_address(0), since);
}
