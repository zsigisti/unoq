/*
 * Sampling profiler: where every CPU was at each clock tick.
 *
 *	echo 1 > /dev/kprof; program; echo 0 > /dev/kprof; cat /dev/kprof > f
 *
 * and tools/kprof.py names the addresses on the build host.  Idle CPUs are
 * not recorded.  Code that runs with interrupts off is charged to the place
 * that turns them on again.
 */
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/malloc.h>
#include <sys/uio.h>
#include <sys/rwlock.h>
#include <sys/kprof.h>
#include <machine/cpu.h>
#include <machine/frame.h>

#define NUP		4
#define PER_CHUNK	2048
#define NCHUNK		64		/* 128k samples: 32 s of 4 busy CPUs */

struct sample {
	uint64_t	pc;
	uint64_t	lr;
	uint64_t	up[NUP];	/* callers, kernel samples only */
	uint32_t	pid;
	uint16_t	cpu;
	uint16_t	user;
	char		comm[8];
};
_Static_assert(sizeof(struct sample) == 64, "sample");

static struct sample	*chunk[NCHUNK];
static uint32_t		 next;
static volatile int	 running;
static struct rwlock	 kprof_lock = RWLOCK_INITIALIZER("kprof");

/* every CPU, from hardclock() */
void
kprof_tick(struct trapframe *tf)
{
	struct proc *p = curproc;
	struct sample *s;
	uint32_t i;

	if (!running || p == NULL || p == curcpu()->ci_idleproc)
		return;
	i = __atomic_fetch_add(&next, 1, __ATOMIC_RELAXED);
	if (i >= NCHUNK * PER_CHUNK) {
		running = 0;
		return;
	}
	s = &chunk[i / PER_CHUNK][i % PER_CHUNK];
	memset(s, 0, sizeof(*s));
	s->pc = tf->tf_elr;
	s->lr = tf->tf_lr;
	s->pid = p->p_p->ps_pid;
	s->cpu = cpu_number();
	s->user = TRAPF_USERMODE(tf);
	memcpy(s->comm, p->p_p->ps_comm, sizeof(s->comm));
	if (!s->user) {
		/* never outside this thread's stack, whatever x29 holds */
		vaddr_t fp = tf->tf_x[29], lo = p->p_kstack;
		vaddr_t hi = (vaddr_t)p->p_tf;

		for (int n = 0; n < NUP && lo != 0 && fp >= lo &&
		    fp + 16 <= hi && (fp & 7) == 0; n++) {
			s->up[n] = ((uint64_t *)fp)[1];
			if (((uint64_t *)fp)[0] <= fp)
				break;
			fp = ((uint64_t *)fp)[0];
		}
	}
}

int
kprof_write(struct uio *uio)
{
	char c[8];
	size_t n = MIN(sizeof(c), uio->uio_resid);
	int err;

	if (n == 0)
		return 0;
	if ((err = uiomove(c, n, uio)) != 0)
		return err;
	uio->uio_resid = 0;
	rw_enter_write(&kprof_lock);
	running = 0;
	if (c[0] == '1') {
		for (int i = 0; i < NCHUNK; i++)
			if (chunk[i] == NULL)
				chunk[i] = malloc(PER_CHUNK *
				    sizeof(struct sample), M_TEMP, M_WAITOK);
		next = 0;
		__atomic_store_n(&running, 1, __ATOMIC_RELEASE);
	}
	rw_exit_write(&kprof_lock);
	return 0;
}

int
kprof_read(struct uio *uio)
{
	int err = 0;

	rw_enter_read(&kprof_lock);
	while (!running && uio->uio_resid > 0 && err == 0) {
		size_t cs = PER_CHUNK * sizeof(struct sample);
		size_t end = (size_t)MIN(next, NCHUNK * PER_CHUNK) *
		    sizeof(struct sample), o = uio->uio_offset;

		if (uio->uio_offset < 0 || o >= end)
			break;
		err = uiomove((char *)chunk[o / cs] + o % cs,
		    MIN(MIN(cs - o % cs, end - o), uio->uio_resid), uio);
	}
	rw_exit_read(&kprof_lock);
	return err;
}
