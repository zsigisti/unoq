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
| 2 | `vfs_mountlock`, then `mp->mnt_lock` | srwlock (sleeping, recursive per thread in both modes) | mount list and `v_mountedhere`; one file system's inodes, directories and allocation maps: shared for lookup/read/readdir/getattr, exclusive for changes (built in step 4 instead of per-vnode locks, see Progress) |
| 3 | `fdp->fd_lock` | rwlock | descriptor table slots, cwd/root of a filedesc |
| 4 | `vm->vm_lock` | rwlock | map entries (write), faults (read) |
| 5 | socket: `NET_LOCK` for every domain (`solock`) | rwlock with its own interlock | whole network stack + sockets (subsystem lock, a later step can split it) |
| 6 | per-object: pipe `pp->lock`, `fifo_lock`, tty/pty `t_lock` (srwlock), `sem_lock`, `msg_lock`, `shm_mtx`, `ftlock`, `thrsleep_lock`, `vn_klock`, kqueue `kq_mtx`, ktrace, sysctl | rwlock, srwlock or mutex | their own state; copyin/copyout under them fault into `vm_lock` after |
| 7 | `pr->ps_mtx` | mutex | ps_flags, ps_siglist, ps_threads, single-threading, ps_klist |
| 8 | `bcache_mtx` | mutex | buffer hash, free lists, b_flags; B_BUSY owners sleep on the buf |
| 9 | `mp->mnt_vmtx`, `vp->v_mtx`, `nc_mtx` | mutex | a mount's vnode cache (FFS inode hash/list, tmpfs `tn_vnode`), v_usecount 0<->1, v_holdcnt; v_writecount/v_textcount; the name cache |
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
- **Step 4, VFS**: no per-vnode locks: one `mnt_lock` per mount, a
  sleeping srwlock (recursive per thread in both modes, writer-preferring),
  taken by the VOP wrappers in `vfs_vops.c` (`VOP(vp, op)`): shared for
  lookup/read/readdir/getattr/readlink/open/close/bmap, exclusive for
  anything that changes the tree or a file.  Device, FIFO and socket
  vnodes take none for I/O.  Writes copy user data into a kernel bounce
  buffer before taking the lock (256 KiB chunks: a bigger write is not
  atomic against a concurrent reader), so no user fault happens under an
  exclusive mount lock.  A file read from a page fault (vm_lock held)
  uses `srw_enter_shared_nowq`, which waits only for an active writer,
  not for queued ones, so a fault cannot deadlock behind a writer that
  wants vm_lock.  `v_usecount` atomic; the last `vrele` holds the vnode
  (`v_holdcnt`, under `mnt_vmtx`) across `vop_inactive`; a thread holding
  a mount lock hands its last vrele to the `vrele` kthread.
  `vfs_mountlock` for the mount list, mount/unmount and crossing mount
  points; `bcache_mtx` for the buffer cache (flags atomic, `BUF_SET`);
  `nc_mtx` for the name cache; `f_offset` serialised per open file
  (`foffset_lock`) for read/write/lseek/getdents; `v_writecount`/
  `v_textcount` under `v_mtx` (ETXTBSY).  Swap files on a file system
  without `bmap` (tmpfs) are refused with ENODEV: their I/O would take
  the mount lock under `vm_lock`.
  QEMU, witness, FFS on a fresh `newfs`: 4 writers doing dd/cat/mv/ln/rm
  with 8 parallel `find`s, 4 parallel cp/cmp/exec of ksh, `rm -rf`,
  filemaptest, swaptest on an FFS swap file, fork storm, umount, fsck
  clean; tmpfs: the same plus flocktest, fcntltest, smpstress, pttest,
  kqtest.  No witness reports.
- **Step 5, IPC and ttys**: pipes under a per-pipe rwlock (also their
  klist's lock); FIFOs under one `fifo_lock`; vnode klists under
  `vn_klock` (the read filter gets the file size outside it).  Every tty
  has `t_lock`, a srwlock; `srw_sleep` lets go of it while asleep.  A pty
  pair runs both sides under the slave's `t_lock`; the pty table is
  under `pty_tablelock`, and PTMGET reserves its pair until the master is
  open.  SysV: `sem_lock` and `msg_lock` (rwsleep) around each call,
  `shm_mtx` for segments (shmat now builds page tables with
  `pmap_prepare` and enters PTEs under `pm_lock`).  futex and
  `__thrsleep` queues under `ftlock`/`thrsleep_lock`, held from the user
  word check to `rwsleep`.  sigio was already under `proctree_mtx`.  All
  kqueue filters are MP-safe except the device poll filter in
  `spec_vnops.c`, which goes with the drivers (step 7).
- **Step 4 fix (uncommitted)**: name-changing VOPs re-check their names
  under the exclusive mount lock (`name_is` in `vfs_vops.c`); a stale
  lookup returns `ERELOOKUP` and the syscall dispatcher reruns the
  syscall (`vn_open` retries by itself).  Found because `ffs_create`
  never checked for an existing name: two `open(O_CREAT)`s could make a
  duplicate entry.  New `tests/namerace/nameracetest`: QEMU, FFS and
  tmpfs, 3 parallel runs, fsck clean.
- **Step 6, network (in progress, uncommitted)**: `unp_vnlock` for unix
  socket bind/connect/detach (stands in for OpenBSD's vnode lock);
  `ifnet_lock` (srwlock) for interface configuration, ifioctl, cloning,
  attach/detach and `if_unit`; `if_drvlock` per interface around every
  driver `if_ioctl` (`if_drvioctl`), compat `if_start` and watchdog;
  `rt_xlock` (recursive srwlock) for the routing `[X]` fields and IP
  options; `bpf_lock` for bpf's lists; giant uses inside exclusive
  NET_LOCK dropped (in.c, in6.c, link-state task, igmp).  Order:
  ifnet_lock, if_cloners_lock, bpf_lock, NET_LOCK, rt_xlock,
  if_maddrlock, if_drvlock.  Still giant: MROUTING and IPsec paths (not
  built).  Builds; the QEMU net test (scratchpad guest-net2.txt: ping,
  UDP/TCP 100 MiB both ways, route add/delete, ifconfig lo create/
  destroy stress, unix sockets, witness) first panicked at boot on the
  `rtable_l2set` assert (boot-time `loopattach` held no ifnet_lock);
  `loopattach` now takes ifnet_lock like `if_clone_create`.  Rerun
  2026-12-21: ping, UDP, TCP 100 MiB both ways (37/44 MB/s), route
  add/delete, lo1 create/ping/destroy, v6 address add/ping6/delete,
  ifconfig/route/netstat + lo create/destroy stress, 4 parallel unix
  socket streams (3 276 800 bytes each), smpstress: all pass, no witness
  reports.
- **Full QEMU rerun 2026-12-21 (uncommitted tree, witness)**: FS stress on
  FFS, filemaptest, nameracetest (FFS + tmpfs, 3 parallel), pttest,
  kqtest, sigiotest, ipc (pty/sysv/fifo), pipes, FIFO, ptys, job control,
  smpstress x2, thrtest, flocktest, fcntltest, glocktest stress: pass;
  fsck clean, no witness reports.  swaptest 300 on an FFS swap file in a
  512 MiB guest is marginal (0-9 500 pages actually reach swap, so
  "pages went to swap" fails some runs; its errno is stale); swaptest 420
  passes.  schedtest `scale` fails (4 procs reach 1.8-2.5x): the same on
  93a0814, so QEMU, not this work.  Don't run swaptest on `/swapfile`
  with -m 512M: root is a tmpfs ramdisk, so filling it runs the guest out
  of RAM (processes then die with SIGSEGV, not ENOSPC).
- **Step 7, drivers**: the disk layer serializes a driver's `dk_ioctl`
  with its I/O, as it already did strategy calls (`disk_busy_enter`), so
  drivers need no request locks of their own (vioblk's was dropped).  The
  label and its flags are read and replaced whole under a per-disk spin
  mutex `dk_mtx` (bounds checks run anywhere), relabels (read/set/write)
  are serialized by `dk_lblock`, and a disk is visible to `disk_lookup`
  only once its label is read.  Device kqueue: the poll list has its own
  rwlock `spec_poll_lock` (before `t_lock`), its filters are MP-safe, and
  the timeout is set up statically.  qcuart and viconsole fill their
  transmitters under `t_lock` (their tx tasks took no lock, and write()
  refilled outside it); viconsole's tx ring has `sc_txmtx` against its
  interrupt.  gpio: `sc_lock` per controller around ioctls (a
  GPIOPINBATCH stays one unit).  SPMI: `spmi_mtx` per transfer.  qcgcc:
  `qup_mtx` for the QUP clock vote register.  The syncer runs without the
  giant lock.  Checked and left alone: sdhc (its ioctl now goes through
  the disk layer), dwc3 (`sc->lock`, console via `prf_lock`), qci2c (one
  user after attach), virng, pf (`pfioctl_rw`), the qcom clock/power/SMMU
  drivers (attach, clock interrupt, or per controller).
  New `tests/kq/devkqtest` (pty readiness/latency/EOF, 4 processes
  churning knotes).  QEMU, witness, 512 MiB: disklabel ioctls racing raw
  reads and FFS writes; 4 writers on a virtio console (all 800 lines
  arrive); devkqtest; the full regression set: pass, fsck clean.
  Board-only, untested: qcuart, gpio, SPMI RTC, qcgcc.
- **Step 8, kernel threads, timeouts, tasks, syscalls**: softclock, systq and
  systqmp run without the giant lock (every callback was checked: they take
  NET_LOCK, PF_LOCK, `t_lock`, `bd_mtx`, `ft_mtx` or touch only their own
  state; pf's syncookie key rotation now takes NET_LOCK + PF_LOCK as its
  ioctls do).  softnet is unlocked by default: its old swaptest segfault was
  the dangling `vm_hint`; `softnet=giant` puts it back for bisecting.  ttyd,
  schedcpu and the syncer run unlocked; exit1, ktrace (one record = one VOP
  write under the mount lock) and ypconnect lost their giant sections.
  Swap: `swapctl_lock` serializes ON/OFF/STATS; the area appears and goes
  under `swap_slk` (`slot_alloc` hands out slots only while `swap_vp` is
  set, swapoff detaches with `swap_used == 0` checked under the same lock).
  Faults read swap and files under the shared `vm_lock` without the giant
  lock; a fault on a slot still being written waits with `vm_lock`
  dropped (the writer needs it back).  fork may now copy a marker during
  the write: the child holds a slot reference; if the write fails, the slot
  stays allocated, marked bad (`swap_bad`, swap-in gives EIO) until its last
  reference goes, instead of being freed under the child.  The pagedaemon
  releases an address space whose process is gone (only its reference is
  left) at once instead of swapping it out and keeping its slots until the
  pass ends (swaptest's "slots freed after munmap" now waits up to 3 s).
  Credentials: `cred_lock` makes each set*id/setgroups a refresh + check +
  publish; rlimits under `ps_mtx` (`proc_setrlimit`, also for Linux
  prlimit64); settime under `settime_lock`; sysctl under `sysctl_lock`
  (exclusive for writes).  Trap: `tools/mksyscalls.py` finds `sys_*` by
  their definitions in the source text, so a macro-generated `sys_*` is
  wired to ENOSYS (it broke ping once); compare the generated table.
- **Step 9, the giant lock deleted**: `KERNEL_LOCK`/`KERNEL_UNLOCK`/
  `KERNEL_LOCKED`, `kernel_lock_release_all`/`reacquire`, the syscall-entry
  acquisition and the lock-free table (`sys_nolock[]`, `syscall=giant`,
  `kern.1001`), glockstat (`kern.1000`, `userland/glockstat`,
  sys/glockstat.h, `p_glsite`), `TASKQ_UNLOCKED` and `softnet=giant`,
  witness's giant class, and the drop-the-lock helpers
  (`disk_io_wait_begin/end`, /dev/zero and /dev/random, sleep, stop,
  single-thread parking, thread exit).  `KERNEL_*` is left undefined on
  purpose, so vendored code that relies on it does not build (the
  MROUTING/IPsec blocks in ip_input/ip_output still name it; both are
  compiled out).  kqueue: every filter is `FILTEROP_MPSAFE` and every
  klist has lock ops; both are now asserted instead of falling back.
  qcrpm requests take `rpm_lock` (they ran at attach only; Bluetooth will
  switch supplies at runtime).  The giant-lock watchdog became a stall
  watchdog: hardclock counts, per CPU, ticks spent in the kernel without a
  context switch (`ci_nswitch`), and CPU 0 reports a CPU stuck for 5 s, or
  one whose clock stopped (interrupts off), then resets after 15 s with
  `panic=reboot`.  sys/unoq_sysctl.h keeps the two private sysctls still
  in use (`kern.1002` BORE, `kern.1003` faultprof).  glocktest keeps its
  stress checks; `bench` reports calls/s only.
