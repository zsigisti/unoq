/* srwlock(9) on unoq: see sys/sys/srwlock.h.  After the vm_lock design. */
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/srwlock.h>
#include <sys/waitstat.h>
#include <sys/witness.h>
#include <machine/cpu.h>

/* every srwlock of one name is one witness class */
#define SRW_WKEY(l)	((const void *)(l)->sl_name)

void
srw_init(struct srwlock *l, const char *name)
{
	memset(l, 0, sizeof(*l));
	l->sl_spin.owner = -1;
	l->sl_name = name;
}

static uint64_t
srw_unlock_spin(void *arg)
{
	struct spinlock *s = arg;
	uint64_t daif = s->saved_daif;

	s->owner = -1;
	__atomic_store_n(&s->locked, 0, __ATOMIC_RELEASE);
	return daif;
}

/* curproc's shared-hold record for l, or -1 */
static int
srw_slot(struct proc *p, struct srwlock *l)
{
	for (int i = 0; i < SRWL_NSHARED; i++)
		if (p->p_srl[i] == l)
			return i;
	return -1;
}

void
srw_enter(struct srwlock *l)
{
	struct proc *p = curproc;
	uint64_t since;

	if (srw_slot(p, l) >= 0)
		panic("srw_enter %s: exclusive asked while holding it shared",
		    l->sl_name);
	spin_lock(&l->sl_spin);
	if (l->sl_owner == p) {
		l->sl_depth++;
		spin_unlock(&l->sl_spin);
		WITNESS_ACQ(WIT_SRWLOCK, SRW_WKEY(l), l->sl_name, 1);
		return;
	}
	while (l->sl_owner != NULL || l->sl_readers != 0) {
		l->sl_wwaiting++;
		since = READ_SPECIALREG(cntvct_el0);
		sleep_interlocked(l, 0, l->sl_name, 0, srw_unlock_spin,
		    &l->sl_spin);
		spin_lock(&l->sl_spin);
		l->sl_wwaiting--;
		waitstat_lock(WS_SRWLOCK, l->sl_name, since);
	}
	l->sl_owner = p;
	l->sl_depth = 1;
	spin_unlock(&l->sl_spin);
	WITNESS_ACQ(WIT_SRWLOCK, SRW_WKEY(l), l->sl_name, 0);
}

static void srw_shared(struct srwlock *, int);

void
srw_enter_shared(struct srwlock *l)
{
	srw_shared(l, 1);
}

/*
 * For a page fault's file read (vm_lock held, maybe another mount's lock
 * shared): queued writers don't hold anything, and waiting behind them
 * while holding a shared lock they may be queued on is a cycle.  This
 * waits only for an active exclusive holder, and exclusive holders never
 * touch user memory (writes are copied in first, vfs_vops.c) nor take an
 * address-space lock, so it can't close one.  Witness, which can't tell
 * the modes apart, records no order for it (as for a trylock): the other
 * direction, a reader's copyout faulting (mntlk -> vm_lock), is real.
 */
void
srw_enter_shared_nowq(struct srwlock *l)
{
	srw_shared(l, 0);
}

static void
srw_shared(struct srwlock *l, int fair)
{
	struct proc *p = curproc;
	int i = srw_slot(p, l);
	uint64_t since;

	if (i >= 0) {			/* nested: never waits */
		p->p_srln[i]++;
		WITNESS_ACQ(WIT_SRWLOCK, SRW_WKEY(l), l->sl_name, 1);
		return;
	}
	spin_lock(&l->sl_spin);
	if (l->sl_owner == p) {		/* exclusive owner: just nests */
		l->sl_depth++;
		spin_unlock(&l->sl_spin);
		WITNESS_ACQ(WIT_SRWLOCK, SRW_WKEY(l), l->sl_name, 1);
		return;
	}
	/* queued writers go first, so a stream of readers can't starve them */
	while (l->sl_owner != NULL || (fair && l->sl_wwaiting != 0)) {
		l->sl_waiters++;
		since = READ_SPECIALREG(cntvct_el0);
		sleep_interlocked(l, 0, l->sl_name, 0, srw_unlock_spin,
		    &l->sl_spin);
		spin_lock(&l->sl_spin);
		l->sl_waiters--;
		waitstat_lock(WS_SRWLOCK, l->sl_name, since);
	}
	l->sl_readers++;
	spin_unlock(&l->sl_spin);
	for (i = 0; i < SRWL_NSHARED && p->p_srl[i] != NULL; i++)
		;
	if (i == SRWL_NSHARED)
		panic("srw_enter_shared: more than %d held", SRWL_NSHARED);
	p->p_srl[i] = l;
	p->p_srln[i] = 1;
	WITNESS_ACQ(WIT_SRWLOCK, SRW_WKEY(l), l->sl_name, !fair);
}

void
srw_exit(struct srwlock *l)
{
	struct proc *p = curproc;
	int i, wake = 0;

	WITNESS_REL(WIT_SRWLOCK, SRW_WKEY(l));
	if ((i = srw_slot(p, l)) >= 0) {
		if (--p->p_srln[i] > 0)
			return;
		p->p_srl[i] = NULL;
		spin_lock(&l->sl_spin);
		KASSERT(l->sl_readers > 0);
		wake = --l->sl_readers == 0 && l->sl_wwaiting != 0;
		spin_unlock(&l->sl_spin);
		if (wake)
			wakeup(l);
		return;
	}
	spin_lock(&l->sl_spin);
	if (l->sl_owner != p || l->sl_depth <= 0)
		panic("srw_exit %s: not held", l->sl_name);
	if (--l->sl_depth == 0) {
		l->sl_owner = NULL;
		wake = l->sl_waiters != 0 || l->sl_wwaiting != 0;
	}
	spin_unlock(&l->sl_spin);
	if (wake)
		wakeup(l);
}

int
srw_sleep(const volatile void *chan, struct srwlock *l, int pri,
    const char *wmesg, int timo)
{
	struct proc *p = curproc;
	int depth, err;

	KASSERT(l->sl_owner == p);
	WITNESS_REL_ALL(WIT_SRWLOCK, SRW_WKEY(l));
	spin_lock(&l->sl_spin);
	depth = l->sl_depth;
	l->sl_owner = NULL;
	l->sl_depth = 0;
	if (l->sl_waiters != 0 || l->sl_wwaiting != 0)
		wakeup(l);	/* sched_lock under sl_spin, as sleep's */
	/* queued on chan before sl_spin goes: a wakeup can't slip by */
	err = sleep_interlocked(chan, pri, wmesg, timo, srw_unlock_spin,
	    &l->sl_spin);
	srw_enter(l);
	spin_lock(&l->sl_spin);
	l->sl_depth = depth;
	spin_unlock(&l->sl_spin);
	for (int i = 1; i < depth; i++)
		WITNESS_ACQ(WIT_SRWLOCK, SRW_WKEY(l), l->sl_name, 1);
	return err;
}

int
srw_held(struct srwlock *l)
{
	return l->sl_owner == curproc || srw_slot(curproc, l) >= 0;
}

int
srw_held_excl(struct srwlock *l)
{
	return l->sl_owner == curproc;
}
