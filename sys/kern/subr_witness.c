/*
 * witness-lite: lock-order checking, on with the boot option "witness"
 * ("witness=panic" panics on the first report instead of printing).
 *
 * Locks are grouped into classes: the giant lock, the address-space lock
 * (every vmspace's vm_lock is one class), rwlocks by name, mutexes by
 * name or by the code that initialised them.  Each thread keeps the
 * classes it holds.  Taking class B while holding A records the order
 * A -> B; if B already reaches A through recorded orders, the two paths
 * can deadlock against each other, and the first such cycle per pair is
 * reported with the call chain.
 *
 * The giant lock is not in the graph: every wait for a sleeping lock
 * (rwlock, vm_lock) goes through sleep_interlocked, which lets go of the
 * giant lock, so "giant -> rwlock" and "rwlock -> giant" cannot deadlock
 * against each other.  Two rules are checked directly instead, because
 * mutexes spin with interrupts masked: no giant lock and no sleeping
 * lock may be taken while a mutex is held.
 *
 * Left out: raw spinlocks (sched_lock and friends, inline everywhere),
 * locks taken in interrupt context, and try-locks (they never wait, so
 * they cannot close a cycle; they are still recorded as held).
 */
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/lock.h>
#include <sys/witness.h>
#include <machine/cpu.h>

#define WIT_CLASSES	256
#define WIT_WORDS	(WIT_CLASSES / 64)

struct wit_class {
	const void	*key;
	const char	*name;		/* rwlock/mutex name, or NULL */
	int		 kind;
	void		*site;		/* where it was first taken */
};

static struct wit_class wit_cls[WIT_CLASSES];
static int wit_ncls;
static uint64_t wit_after[WIT_CLASSES][WIT_WORDS];	/* a -> b seen */
static uint64_t wit_told[WIT_CLASSES][WIT_WORDS];	/* reported pairs */
static struct spinlock wit_lock;
int witness_on, witness_panic;
static int wit_overflow;
unsigned witness_reports;

static const char *const wit_kinds[] = { "?", "giant", "vm_lock", "rwlock",
    "mutex", "srwlock" };

void
witness_init(void)
{
	const char *v = cmdline_get("witness");

	if (v == NULL)
		return;
	witness_panic = strcmp(v, "panic") == 0;
	witness_on = 1;
	printf("witness: lock-order checking on%s\n",
	    witness_panic ? " (panic on report)" : "");
}

/* class id for key, created on first use; -1 when the table is full */
static int
wit_class(int kind, const void *key, const char *name, void *site)
{
	unsigned h = ((uintptr_t)key >> 3) * 2654435761u % WIT_CLASSES;

	for (int n = 0; n < WIT_CLASSES; n++, h = (h + 1) % WIT_CLASSES) {
		if (wit_cls[h].key == key && wit_cls[h].kind == kind)
			return h;
		if (wit_cls[h].key == NULL) {
			if (wit_ncls >= WIT_CLASSES - 8) {
				if (!wit_overflow++)
					printf("witness: class table full\n");
				return -1;
			}
			wit_cls[h].key = key;
			wit_cls[h].kind = kind;
			wit_cls[h].name = name;
			wit_cls[h].site = site;
			wit_ncls++;
			return h;
		}
	}
	return -1;
}

static int
wit_get(const uint64_t m[][WIT_WORDS], int a, int b)
{
	return (m[a][b / 64] >> (b % 64)) & 1;
}

static void
wit_set(uint64_t m[][WIT_WORDS], int a, int b)
{
	m[a][b / 64] |= 1ULL << (b % 64);
}

/* does `from` reach `to` through recorded orders? (iterative DFS) */
static int
wit_reaches(int from, int to)
{
	static uint64_t seen[WIT_WORDS];
	static uint16_t stack[WIT_CLASSES];
	int sp = 0;

	memset(seen, 0, sizeof(seen));
	stack[sp++] = from;
	seen[from / 64] |= 1ULL << (from % 64);
	while (sp > 0) {
		int c = stack[--sp];

		if (c == to)
			return 1;
		for (int w = 0; w < WIT_WORDS; w++) {
			uint64_t next = wit_after[c][w] & ~seen[w];

			seen[w] |= next;
			while (next) {
				int b = w * 64 + __builtin_ctzll(next);

				next &= next - 1;
				stack[sp++] = b;
			}
		}
	}
	return 0;
}

static void
wit_name(int c, char *buf, size_t len)
{
	struct wit_class *k = &wit_cls[c];

	if (k->name)
		snprintf(buf, len, "%s \"%s\"", wit_kinds[k->kind], k->name);
	else if (k->kind == WIT_GIANT || k->kind == WIT_VMLOCK)
		snprintf(buf, len, "%s", wit_kinds[k->kind]);
	else
		snprintf(buf, len, "%s %p", wit_kinds[k->kind], k->key);
}

static int
wit_usable(struct proc *p)
{
	return witness_on && p != NULL && curcpu()->ci_idepth == 0;
}

void
witness_acquire(int kind, const void *key, const char *name, int trylock,
    void *site)
{
	struct proc *p = curproc;
	int c, bad = -1;

	if (!wit_usable(p))
		return;
	spin_lock(&wit_lock);
	c = wit_class(kind, key, name, site);
	if (c < 0)
		goto out;
	for (int i = 0; i < p->p_wit_n; i++)
		if (p->p_wit_held[i] == c)	/* recursion (giant, vm_lock) */
			goto push;
	if (!trylock) {
		for (int i = 0; i < p->p_wit_n; i++) {
			int a = p->p_wit_held[i];

			if (kind != WIT_MUTEX && wit_cls[a].kind == WIT_MUTEX) {
				/* rule: nothing that sleeps or spins on giant */
				if (!wit_get(wit_told, a, c)) {
					wit_set(wit_told, a, c);
					bad = a;
				}
				continue;
			}
			if (kind == WIT_GIANT || wit_cls[a].kind == WIT_GIANT)
				continue;	/* not in the graph (above) */
			if (wit_get(wit_after, a, c))
				continue;
			if (wit_reaches(c, a)) {
				if (!wit_get(wit_told, a, c)) {
					wit_set(wit_told, a, c);
					bad = a;
				}
				continue;	/* never record the cycle */
			}
			wit_set(wit_after, a, c);
		}
	}
push:
	if (p->p_wit_n < WIT_HELD)
		p->p_wit_held[p->p_wit_n++] = c;
	else if (!wit_overflow++)
		printf("witness: more than %d locks held\n", WIT_HELD);
out:
	spin_unlock(&wit_lock);
	if (bad >= 0) {
		char an[48], cn[48];

		wit_name(bad, an, sizeof(an));
		wit_name(c, cn, sizeof(cn));
		witness_reports++;
		if (wit_cls[bad].kind == WIT_MUTEX && kind != WIT_MUTEX)
			printf("witness: %s taken at %p while holding %s "
			    "(a mutex: may not sleep or take giant; pid %d "
			    "%s)\n", cn, site, an, p->p_p->ps_pid,
			    p->p_p->ps_comm);
		else {
			printf("witness: lock order reversal: %s taken at %p "
			    "while holding %s (pid %d %s)\n", cn, site, an,
			    p->p_p->ps_pid, p->p_p->ps_comm);
			printf("witness:   established order: %s -> ... -> %s "
			    "(first %s at %p)\n", cn, an, cn, wit_cls[c].site);
		}
		/* the call chain (frame pointers are kept in this kernel) */
		uint64_t *fp = __builtin_frame_address(0);
		printf("witness:   stack:");
		for (int i = 0; i < 10 && fp != NULL &&
		    (uint64_t)fp >= 0xffffff8000000000ULL; i++) {
			printf(" %llx", (unsigned long long)fp[1]);
			fp = (uint64_t *)fp[0];
		}
		printf("\n");
		if (witness_panic)
			panic("witness");
	}
}

/* drop one hold of the class (the innermost one) */
void
witness_release(int kind, const void *key)
{
	struct proc *p = curproc;

	if (!wit_usable(p))
		return;
	spin_lock(&wit_lock);
	unsigned h = ((uintptr_t)key >> 3) * 2654435761u % WIT_CLASSES;
	int c = -1;
	for (int n = 0; n < WIT_CLASSES; n++, h = (h + 1) % WIT_CLASSES) {
		if (wit_cls[h].key == NULL)
			break;
		if (wit_cls[h].key == key && wit_cls[h].kind == kind) {
			c = h;
			break;
		}
	}
	for (int i = p->p_wit_n - 1; c >= 0 && i >= 0; i--)
		if (p->p_wit_held[i] == c) {
			memmove(&p->p_wit_held[i], &p->p_wit_held[i + 1],
			    (p->p_wit_n - i - 1) * sizeof(p->p_wit_held[0]));
			p->p_wit_n--;
			break;
		}
	spin_unlock(&wit_lock);
}

/* drop every hold of the class (vm_lock_release_all, sleeps) */
void
witness_release_all(int kind, const void *key)
{
	struct proc *p = curproc;
	int n;

	if (!wit_usable(p))
		return;
	do {
		n = p->p_wit_n;
		witness_release(kind, key);
	} while (p->p_wit_n < n);
}

/* boot option witness=selftest: a deliberate A -> B, B -> A */
void
witness_selftest(void)
{
	static int a, b;
	unsigned before = witness_reports;

	if (!witness_on || cmdline_get("witness") == NULL ||
	    strcmp(cmdline_get("witness"), "selftest") != 0)
		return;
	witness_acquire(WIT_MUTEX, &a, "selftest-a", 0, NULL);
	witness_acquire(WIT_MUTEX, &b, "selftest-b", 0, NULL);
	witness_release(WIT_MUTEX, &b);
	witness_release(WIT_MUTEX, &a);
	witness_acquire(WIT_MUTEX, &b, "selftest-b", 0, NULL);
	witness_acquire(WIT_MUTEX, &a, "selftest-a", 0, NULL);
	witness_release(WIT_MUTEX, &a);
	witness_release(WIT_MUTEX, &b);
	/* the mutex rule: no giant lock under a mutex */
	witness_acquire(WIT_MUTEX, &a, "selftest-a", 0, NULL);
	witness_acquire(WIT_GIANT, &b, NULL, 0, NULL);
	witness_release(WIT_GIANT, &b);
	witness_release(WIT_MUTEX, &a);
	printf("witness: selftest %s\n",
	    witness_reports == before + 2 ? "PASS" : "FAIL");
}
