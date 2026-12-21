# Removing the giant lock (branch `nogiant`)

Decision 2026-12-21 (Zsiga): take the giant lock out of the whole kernel in one branch, then
verify on the board. The board only try-boots this branch; `good.efi` stays on master until
the full test set below passes on hardware. Back up the board's root and /home before the
first board run (FFS or buffer-cache races can corrupt the disk).

How it is done: every subsystem gets its own locks while `KERNEL_LOCK` still exists, so each
step stays correct and QEMU-testable (boot option `witness` checks lock order). The last
step deletes `KERNEL_LOCK`, its call sites, the syscall-entry acquisition and glockstat.

## Already safe without the giant lock

malloc (`mlock`), pool(9) (`pr_mtx`), page allocator (`pglock`), page refcounts (atomic),
swap slot tables (own spinlock), scheduler (`sched_lock`), rwlock(9)/mutex(9)/refcnt,
SMR, the lock-free syscall set, console output queue, /dev/random and /dev/zero.

## Lock map (target)

Order: outer to inner. A lock may be taken while holding only locks above it.

| # | Lock | Kind | Protects |
|---|---|---|---|
| 1 | `proctree_lock` | rwlock | allprocess, zombprocess, allthreads, parent/child links, pgrp/session lists, pid/tid allocation, nprocs |
| 2 | `vp->v_lock` | rwlock (exclusive for now) | inode/tmpfs node contents, directory entries, v_writecount/v_textcount, advlocks, v_socket/v_fifoinfo. Directories: parent before child; rename takes the per-mount `mnt_renamelock` first |
| 3 | `fdp->fd_lock` | rwlock | descriptor table slots, cwd/root of a filedesc |
| 4 | `vm->vm_lock` | rwlock | map entries (write), faults (read) |
| 5 | socket: `NET_LOCK` for every domain (`solock`) | rwlock with its own interlock | whole network stack + sockets (subsystem lock, a later step can split it) |
| 6 | per-object: pipe `pipe_lock`, tty `t_lock`, pty, sysv sem/shm/msg, futex buckets, kqueue `kq_mtx`, ktrace, sysctl | rwlock or mutex | their own state |
| 7 | `pr->ps_mtx` | mutex | ps_flags, ps_siglist, ps_threads, single-threading, ps_klist |
| 8 | `bcache_mtx` | mutex | buffer hash, free lists, b_flags; B_BUSY owners sleep on the buf |
| 9 | `ump->um_mtx` (FFS), `vnode_mtx` | mutex | cg/superblock allocation, inode hash; vnode free list, v_usecount changes to/from 0 |
| 10 | `vm->vm_ptlock` | spinlock | PTE updates within one vmspace |
| 11 | driver mutexes, `sched_lock`, allocators | spin | as today |

Swap-out: the pagedaemon marks the victim PTE busy (`ATTR_SW_BUSY`) before it drops
`vm_lock` for the disk write; fork, munmap, mprotect and faults wait for busy PTEs
instead of relying on the giant lock to keep them out.

Kernel threads (taskqs, softclock, pagedaemon, syncer, reaper, alarmd, ttyd) run without
the giant lock; every task and timeout callback takes the lock of what it touches.

## Steps (each builds, boots in QEMU and passes its tests before the next)

1. VM: `vm_lock` rwlock + `vm_ptlock`, busy PTEs for swap-out; fork/exit/mmap/munmap/
   mprotect/brk/fault without the giant lock.
2. Processes: `proctree_lock`, `ps_mtx` for signals/flags/threads; fork, exit, wait4,
   kill, setpgid, ptrace, ktrace.
3. Files: filedesc lock, atomic `f_count`, file list mutex.
4. VFS/FFS/tmpfs/spec/fifo: vnode locks, vnode refcounts, namecache, mount list,
   buffer cache mutex, FFS allocation mutex.
5. Pipes, ttys, ptys, sysv IPC, futex, kqueue, sigio, advlocks.
6. Network: NET_LOCK self-interlocked, solock for all domains, softnet unlocked.
7. Drivers: sdhc, dwc3 (+ACM/NCM), qc*, virtio, uart, gpio, rtc, disk.
8. Kernel threads, timeouts, tasks, sysctl, time/cred/rlimit syscalls.
9. Delete `KERNEL_LOCK`.

## Tests

QEMU (4 vCPU, `witness`): `smpstress`, `swaptest 300`, `filemaptest`, `schedtest`,
`glocktest`, thread/kq/pt/ipc tests, `tests/net/qemu-net-test.sh`, a parallel build
loop, `fsck` clean after each run. Board: `swaptest 1800`, `smpstress`, `filemaptest
/home 2400`, `/home` checksums, `crux unoq --peer` (twice), NCM 100 MiB each way, an
hour of mixed load, `fsck` of root and /home.

## Progress

- **Step 1, VM** (39233e6): faults take the address-space lock shared;
  PTE changes under `pm_lock`; `pmap_prepare()` builds tables before.
- **Step 2, processes**: `proctree_mtx` (process/thread lists, groups,
  sessions, parent links, tty `t_pgrp`/`t_session`, SIGIO ownership,
  `next_alarm`) and `ps_mtx` (threads, credentials, signal state, itimers,
  `ps_vmspace`, exec args).  `ps_holdcnt` keeps a process's memory while
  something uses it unlocked (threads, ptrace copies, ktrace, vfork);
  wait4/waitid free a zombie only at 0.  Flags change atomically
  (`PFLAG_*`/`PSFLAG_*`).  ktrace state is under `ktrace_rwl`.  Signals,
  exit, fork, wait, exec's vfork wakeup, ptrace, ps/top sysctls,
  priorities, itimers, pagedaemon/swapoff walks, job control and the
  kqueue process filter no longer need the giant lock (it is still taken
  at syscall entry until step 9).
  Left for step 3: `uipc_compat.c` KERN_FILE walks processes' fd tables
  under the giant lock.
  QEMU, 4 vCPU, witness: pttest 26/26, kqtest 31/31, sigiotest 19/19,
  ipc tests, smpstress, fork storm, job control, ktrace/kdump,
  filemaptest: all pass, no witness reports.  thrtest's `smp` case fails
  2 runs in 15 on master and on this branch alike (QEMU vCPU parallelism).
- **Step 3, files**: `f_count` atomic; `fd_getfile()` always returns a
  held file (FRELE).  Per table: `fd_lock` (OpenBSD's fdplock, a sleeping
  rwlock) for changes, `fd_fplock` (spin) for lookups; the last frele
  happens outside both (KQRELE checks whether fdplock is already ours).
  open() reserves a larval slot first.  `fd_refs` holds a table for
  KERN_FILE/ttyrevoke walks; exit closes as the owner, unlinks the table
  under `ps_mtx`, then drops it.  `filelist_mtx` for filehead; flock
  table under `flock_mtx`, POSIX record locks under `advlock_rwl`
  (rwsleep for F_SETLKW).  `f_flag` changes via `file_setflags` (f_mtx).
  Still open: `f_offset` updates are not atomic against a concurrent
  read on the same description (step 4, with the vnode lock).
  QEMU, witness: smpstress `fds`/`tforkfd` (new: threads racing
  open/dup2/close on one table, forking meanwhile), flocktest 23/23,
  fcntltest 21/21, kqtest, sigiotest, pttest, ipc, smpstress, filemaptest:
  pass, no witness reports.
