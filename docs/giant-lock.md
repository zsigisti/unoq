# The giant lock: state, hot spots, plan

**Historical.** The giant lock was deleted on branch `nogiant` (step 9,
docs/nogiant.md): `KERNEL_LOCK`, glockstat, `kern.1000`/`kern.1001`, the
lock-free syscall table and the `syscall=giant`/`softnet=giant` options no
longer exist. What follows is the record of how it was measured and taken
apart.

Status 2026-12-11. The kernel still runs almost everything under one
spinning, per-CPU-recursive giant lock (`KERNEL_LOCK`, sys/kern/kern_synch.c).
This file records where it is taken, what holds it longest, what has been
moved out, the order for the next slices, and the rules every slice keeps.

## Measuring it

`glockstat` (base image, /usr/sbin) prints the statistics the lock keeps
about itself, sysctl `kern.1000` (sys/sys/glockstat.h):

    glockstat -r          reset (root), then print
    glockstat -q          one line: acquisitions, contended %, held %, max hold, max spin
    glockstat -h          add the hold-time histogram (log2 counter ticks)
    glockstat -n 0|1      lock-free syscalls off / on (kern.1001, root)

Always on: outermost acquisitions, contended acquisitions, total and
maximum spin and hold time, a log2 histogram of hold times, and the eight
longest holders keyed by site (syscall name, `fault`, a kernel thread by
name). Only the holder writes the counters, so the cost is two counter
reads and a few stores per hold. A `KERNEL_LOCK` in interrupt context is
counted too (`IN INTERRUPT`, plus one console line): that is a bug.
`glocktest bench` (tests/glock) gives calls/s and contention per syscall.

QEMU caveat: under TCG a vCPU thread can be descheduled by the host while
it holds the lock, so QEMU hold times have a long host-load tail, and the
timing of the real SoC (cache maintenance, eMMC) is absent. Board numbers
are the ones that count; QEMU is good for counts and for relative
contention.

## Where it is taken

| Path | File | Notes |
|---|---|---|
| syscall entry | arch/arm64/arm64/syscall.c | every syscall except the lock-free set below |
| user page fault (EL0 abort) | arch/arm64/arm64/trap.c | around `uvm_fault_trap` |
| kernel fault on a user address | trap.c `trap_el1_sync` | only if not already held (lock-free syscalls' copyout) |
| signals at return to user | kern/kern_sig.c `userret`, `trapsignal_fault` | only when something is pending |
| kernel threads, for their whole life | taskq threads (systq, systqmp, softnet*), softclock (timeouts), pagedaemon, syncer, alarmd, reaper, ttyd, init | dropped only while they sleep |
| local sections | kern_fork (child_return), kern_ktrace, kern_event (non-MPSAFE filters, klist without ops), uipc_usrreq, uipc_syscalls, uipc_compat, vionet attach | |

Interrupt handlers never take it: they use mutexes (spinlocks that mask
interrupts) and hand work to a task (`task_add`) that runs in a taskq
thread under the lock. Network receive is: driver interrupt -> mbuf
queue under a mutex -> softnet task under the giant lock.

Every sleep (`tsleep`, `msleep`, `rwsleep`, `yield`) drops the lock
entirely and takes it back at the same depth afterwards
(`kernel_lock_release_all`/`kernel_lock_reacquire`). The sleeper is on the
sleep queue (under `sched_lock`) before the lock is released, so a wakeup
can't slip in between.

## Hold-time hot spots

QEMU, 4 vCPU TCG, busy host (2026-12-11):

| Workload | Longest holders |
|---|---|
| thr/kq/pt/mem/flock/fcntl/sigio/dyn tests (13 s) | fork 17 ms, execve 10 ms, exit 6 ms, user fault 6 ms, futex 6 ms |
| net test (100 MiB TCP each way, 52 s) | read of /dev/urandom 1 MiB: 78 ms, softnet0 31 ms, softclock 20 ms, fork 18 ms, write 14 ms |
| swaptest 300 MB in 256 MB | pagedaemon: repeated stretches > 5 s (hang reports) |

Typical holds are short: in the test suite 90% of holds are under 33 us,
and the lock was held 27% of one CPU's time. Contention is the larger
cost for threaded programs: 40% of acquisitions spun in the test suite,
50-80% in a 4-thread syscall loop.

What the long ones are:

- **Block I/O is synchronous.** `vioblk` (QEMU) still polls the used
  ring under the lock. `sdhc` (eMMC, the board) sleeps on its interrupt
  with the giant lock dropped since 44cecee, but the transfer still runs
  in the caller, one request per disk (`dk_busy`), so nothing overlaps.
  Before that it polled the interrupt status for up to 2 s per command
  (`wait_status`). Every `bread`/`bwrite`, and every swap page (two
  half-page `vn_rdwr` writes per evicted page), keeps all other CPUs out
  for the whole device time. The pagedaemon evicts up to 256 pages between
  `yield()`s, so a scan holds the lock for seconds in QEMU and, with eMMC
  write latency, on the board too. The board's >15 s hang (fixed by
  flushing the TLB once per 256 pages and yielding) was this loop.
- **Long kernel loops without a yield:** fork/exec/exit copy or tear down
  a whole address space under the lock; a 1 MiB read of /dev/urandom
  generates all of it under the lock.
- **softnet and softclock** run every network task and timeout callback
  under the lock; a burst of packets is one long hold.

## Done

1. Statistics (kern.1000, glockstat), with sites per syscall/fault/thread.
2. **Lock-free syscalls** (syscall.c `sys_nolock[]`): getpid, getthrid,
   getuid, geteuid, getgid, getegid, issetugid, `__get_tcb`, `__set_tcb`,
   clock_gettime, clock_getres, gettimeofday, sched_yield. Needed:
   - the boot time is one 64-bit word (`nsecboottime()`), so a lock-free
     clock read can't see half of a settimeofday;
   - a kernel fault on a user address takes the lock when the CPU doesn't
     hold it (copyout from a lock-free syscall);
   - `syscall=giant` boot option and `kern.1001` switch it off.
   Effect in QEMU, 4 threads: those calls stop touching the lock at all
   (from ~200 000 acquisitions per 3 s run, 50-80% contended, to a
   handful) and run 2-3x faster; see the commit message of the syscall
   change for the numbers.

3. 2026-12-20, measured on the board:
   - Long holds bounded: bdiscard via a (dev, blkno) tree and bflush in
     batches (unlink of 64 MiB 184 -> 3 ms); console output queued and
     drained by the tick (4.6 ms -> 92 us); /dev/random and /dev/zero
     reads without the lock. Max hold in a crux run 169 -> 4.7 ms.
   - **Page faults without the giant lock.** Each vmspace has a sleepable,
     recursive `vm_lock` (uvm_map.c); the lock order is giant -> vm_lock.
     Faults take the giant lock only for swap-in and vnode reads. The
     pagedaemon takes it only for the process walk and does a
     `vm_trylock` per vmspace.
     Trap: a fault that waits for memory **must drop its vm_lock**
     (`uvm_fault_page_alloc`), otherwise the pagedaemon skips that
     vmspace forever and the fault gets ENOMEM (swaptest SIGSEGV).
   - Swap slot tables under their own spinlock.
   - rwlock(9) is MP-safe (own spinlock); real SMR (per-CPU read depth
     plus a grace period in uipc_compat.c); softnet taskqs run without
     the giant lock only with the boot option `softnet=mp`
     (`TASKQ_UNLOCKED`): with it, swaptest segfaults on the board, so
     something on the packet path still relies on the giant lock. The
     QEMU net test passes either way. pgsigio takes the giant lock itself.
   - Not done: fork, munmap, mprotect and brk without the giant lock.
     Swap-out drops the vm_lock around its disk write and relies on the
     giant lock to keep those out; letting them run unlocked made swaptest
     segfault. Needs a busy marker that fork/unmap wait on first.

## Plan: next slices, in order

1. **Block I/O completion without the lock.** Biggest board payoff: the
   eMMC and swap holds above. Make `vioblk` and `sdhc` sleep for an
   interrupt (or poll with the giant lock released, under a per-device
   mutex) and let `biowait` sleep. Callers of `dk_strategy` must stop
   assuming a synchronous, non-sleeping call. Medium risk; sdhc_msm can
   only be verified on the board.
2. **Bounded holds in long loops**, the swap-scan pattern: yield every N
   pages in fork/exec/exit address-space copy and teardown, chunk
   /dev/random reads (generate under an RNG mutex, copy out per 64 KiB).
   Low risk, cuts the max hold rather than the average.
3. **More lock-free syscalls**, each with a small lock of its own:
   sigprocmask (mask update atomic, signal posting re-checks), getppid
   (parent pointer under a process mutex), nanosleep (take the lock only
   to check signals), read/write on pipes once pipes have their own
   mutex.
4. **softnet without the giant lock**: `NET_LOCK` is a rwlock whose state
   the giant lock protects (kern_rwlock.c); it needs its own interlock
   first, then the if/route/socket paths audited. Large; touches the
   USB NCM/ECM receive path (owned by the dwc3 work).
5. **pagedaemon without the giant lock**: needs a per-vmspace lock for
   PTE and map changes, which today faults, fork, exit, mmap and
   mprotect all make under the giant lock. Large.

## Invariants

- The giant lock spins, is recursive per CPU, and may be held across a
  sleep only by releasing it (the sleep code does that). Holders may sleep.
- **Never in interrupt context.** Recursion would let a handler "get" the
  lock in the middle of its own CPU's holder's update. Interrupt handlers
  use mutexes, `pool_get(PR_NOWAIT)` and `task_add`. `KERNEL_LOCK` checks
  `ci_idepth` (set by `intr_dispatch`) and reports a violation.
- **Lock order:** giant -> `sched_lock`; giant -> any mutex. Never call
  `KERNEL_LOCK` with `sched_lock` or a mutex held (interrupts are masked
  and the holder may be waiting for that mutex). The sleep code releases
  the giant lock while holding `sched_lock`; that is a release, not an
  acquire, and is fine.
- copyin/copyout must not run with a spinlock held: a fault there may
  take the giant lock and may sleep. (Unchanged rule; the lock-free path
  makes the first half true for every syscall.)
- A lock-free syscall touches only its own thread, process fields that
  never change or are read as one word, the clock, and user memory via
  copyin/copyout. Credentials are read through `p_ucred` only when it
  equals `ps_ucred` (the thread holds a reference; refreshcreds needs the
  lock). ktraced processes take the locked path.
- `boottime_nsec` has one writer at a time (boot, or settimeofday under
  the giant lock) and lock-free readers.
- Statistics are written only by the lock holder; per-CPU counters for
  lock-free syscalls, one cache line each.
- Assertions available: `KERNEL_LOCKED()` / `KERNEL_ASSERT_LOCKED()`,
  `MUTEX_ASSERT_LOCKED`, `spin_held`, the non-recursive check and spin
  report in `mtx_enter`, and the giant-lock hang report (5 s; reset after
  15 s with `panic=reboot`), and witness-lite (`sys/kern/subr_witness.c`):
  boot option `witness` checks lock order between vm_lock, rwlocks and
  mutexes (classes by name or init site, cycles in the learned order
  graph) plus two direct rules: no giant lock and no sleeping lock under
  a mutex. The giant lock is not in the graph, because every wait for a
  sleeping lock drops it. `witness=panic` panics on a report,
  `witness=selftest` checks the checker at boot. 2026-12-20 in QEMU, with
  `softnet=mp`: thr/kq/ipc/pt/flock tests, smpstress, swaptest 300 in
  256M under network load: no reports.
