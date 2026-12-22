# Performance

Everything here was measured on the board (Arduino UNO Q: Qualcomm QRB2210, 4 × Cortex-A53,
2 GB RAM, eMMC, USB 2.0 to a Linux host) unless it says QEMU. Each section says how to
reproduce it.

## How to measure

| Tool | What | Where |
|---|---|---|
| `crux unoq` | the board benchmark: CPU, memory, kernel paths, scheduler under load, raw eMMC, USB link. ~2 min; `--quick` ~20 s | [CRUCIBLE](https://github.com/zsigisti/crucible), `docs/unoq.md` there. Build it with `tools/rust/build.sh <crucible checkout>` |
| `crux peer` | host side of `crux unoq --peer 10.0.0.1:5201` | run on the host; the host needs `10.0.0.1/24` on the `cdc_ncm` interface |
| `schedtest` | scheduler: latency, pipe round trip, fairness, nice, scaling, load average, UI frames; `-B 0\|1` switches BORE | `tests/sched/schedtest.c`, in the base image |
| `strtest` | libc mem/str functions, every size and alignment (correctness) | base image |
| `tests/net/ncm-bench.sh [MiB]` | USB NCM throughput with `nc`, sha256 checked both ends | host |

crux is a general benchmark; nothing in it knows about unoq except that its board mode reads the
kernel's `hz` and the BORE switch to print them. Kernel changes are judged by the same tests
run on Linux, and by small C programs that isolate one path (examples below).

## Current numbers (`crux unoq --peer`, 2026-12-20)

Kernel `001a1ad` (the promoted build, `uname -v` base-f232c42-dirty-20261220.171407: known-bad
fixes, witness, clean-page dropping), two full runs back to back with `crux peer` on the Linux
host. The block is run 1; run 2 is within a few percent everywhere, and the table compares both
with 2026-12-19.

```
[CPU]  ST score 131  MT score 426  speedup 3.26x  (4 threads)
       LZ4 ST 907 MB/s  SHA-256 ST 101.5 MB/s  sort ST 11.42 M/s
[MEM]  STREAM copy 4.83  scale 4.55  add 3.30  triad 3.10 GB/s
[OS]   syscall (getppid)        293 ns
       pipe round trip          p50    6.3 us  p99    7.7 us  max    9.9 us  (n=5000)
       fork + wait              p50    734 us  p99    740 us  max    813 us  (n=300)
       fork + exec + wait       p50   1025 us  p99   1079 us  max   4701 us  (n=150)
       page fault (anon)        1081 ns
       mmap + munmap 64 KiB     3.7 us
       file create/4K/unlink    p50   36.5 us  p99   50.2 us  max   2433 us  (n=500)
[SCHED] 8 hogs; hz 1000, BORE on
       wake late (2 ms), idle   p50    1.2 us  p99   1002 us  max   1002 us  (n=500)
       wake late (2 ms), load   p50   1002 us  p99   1002 us  max   1004 us  (n=500)
       pipe round trip, load    p50    7.9 us  p99    9.1 us  max   12.2 us  (n=500)
       UI frame 6 ms / 16 ms      p50   6516 us  p99   6990 us  max   6999 us  (n=300)  missed 0
       fairness min/max         0.995
       nice 10 vs 0 share       17%
[I/O]  raw device               /dev/rsd0c
       raw seq read             248.2 MB/s
       raw seq read, hogs       247.8 MB/s
       raw random 4K read       p50    180 us  p99    195 us  max   2319 us  (n=1000)
       file write + fsync       23.4 MB/s  (.)
       TCP to 10.0.0.1:5201     board->peer 38.6 MiB/s  peer->board 33.2 MiB/s
[SMP]  1 vs 4 processes          ops/s 1 -> N      speedup
       syscall getppid            1708387 -> 4890110   2.86x
       anon faults 1 MiB             3267 -> 8033      2.46x
       anon faults, threads          3340 -> 1361      0.41x
       mmap+munmap 64K             264142 -> 304859    1.15x
       fork+wait                     1354 -> 1204      0.89x
[OS+]  fork + wait, 256 MiB      p50   10.5 ms  p99   10.7 ms  max   10.8 ms  (n=30)
       page fault (file, cached) 22741 ns
[I/O+] 4K write + fsync         p50   1273 us  p99   7353 us  max   9376 us  (n=200)
       file read, cached, 64K   178 MB/s
       raw seq read, 64K reqs   249.3 MB/s
```

| | 2026-12-19 | 2026-12-20 run 1 / run 2 | |
|---|---|---|---|
| ST / MT score | 131 / 428 | 131 / 426, 131 / 430 | same |
| syscall (getppid) | 276 ns | 293 ns, 293 ns | 6% slower |
| page fault (anon) | 1675 ns | 1081 ns, 1071 ns | 36% faster |
| fork + wait p50 | 711 us | 734 us, 770 us | 3-8% slower |
| fork + exec + wait p50 | 872 us | 1025 us, 1100 us | 18-26% slower |
| raw seq read (HS400) | 239.6 MB/s | 248.2, 249.3 MB/s | 4% faster |
| raw random 4K p50 / p99 | 178 / 215 us | 180 / 195, 177 / 194 us | p99 better |
| file write + fsync | 24.6 MB/s | 23.4, 22.8 MB/s | card variance |
| TCP board → host / host → board | 38.6 / 33.4 MiB/s | 38.6 / 33.2, 39.0 / 33.1 MiB/s | same |

Neither change was bisected. The fork + exec slowdown is the one to chase. Two candidates
from 2026-12-20's commits: file pages are now mapped read-only with the clean-file bit, so
the first write to each data page faults a second time; and every executable mapping is
counted for `ETXTBSY` under the giant lock. The faster anonymous fault probably comes from the
fault path running under the per-vmspace `vm_lock` instead of the giant lock (same day).

crux's fork and fork+exec are slower than a small C program's because crux itself is a large
process (fork costs per resident page, see below). File write + `fsync` varies between 13 and
19 MB/s from run to run (one 16 KiB block per command then; see Storage).

For scale, a laptop with an i5-1245U scores 1055 single-threaded and 3793 multi-threaded.

## CPU and memory

libc's mem/str functions are Arm Optimized Routines (`contrib/openbsd/lib/libc/arch/aarch64/string/aor/`,
MIT OR Apache-2.0); the kernel uses AOR's integer memcpy and scalar memset, and copyin/copyout
move 32 bytes per loop instead of one byte per `ldtr`/`sttr`. crux, 3 s × 3:

| Benchmark | OpenBSD generic libc | Arm Optimized Routines |
|---|---|---|
| LZ4, single thread | 310 MB/s | 912 MB/s |
| Score, single thread | 101 | 126 |
| Score, 4 threads | 352 | 415 |

A static musl Linux build of the same crux ran LZ4 at 910 MB/s under the Linuxulator before
the change, which is how the slow memcpy was found. (crux's own scores went from 126/411 to
131/430 between runs when its CPU tests moved from 3 s × 3 to 2 s × 3; compare like with like.)

## Scheduler

EEVDF with BORE's burst penalty, written from the papers (`sys/kern/kern_synch.c`), on a
1000 Hz tick. `schedtest`, 8 CPU hogs on the 4 cores:

| Measurement | 4.4BSD priorities, 100 Hz | EEVDF, 1000 Hz | EEVDF + BORE, 1000 Hz |
|---|---|---|---|
| 2 ms sleeper, lateness median / p99 | 8.0 / 8.0 ms | 1.0 / 1.0 ms | 1.0 / 1.0 ms |
| Pipe round trip, median / p99 | 5 / 6 us | 7 / 429 us | 7 / 9 us |
| UI-like frame (6 ms of work every 16 ms), median / p99 | not measured | 13.5 / 16.7 ms, 3 of 200 missed | 6.5 / 7.0 ms, none missed |
| CPU share, nice 10 vs nice 0 | 34% | 16% | 16% |
| Fairness among equal hogs, min/max | 0.98 | 0.995 | 0.999 |

- Wake-up lateness is set by the tick: a sleep ends at a tick, so at 100 Hz a 2 ms sleep woke
  8 ms late with any scheduler. The 1000 Hz tick costs under 1% of throughput (crux LZ4 913 to
  906 MB/s).
- BORE is what keeps short-running work (a UI, a shell) as fast as on an idle machine. Turn it
  off with the `nobore` boot option or `schedtest -B 0`.
- Before the 4.4BSD scheduler the run queue was one FIFO with a 50 ms quantum (QEMU: 2 ms
  sleeper 68.6 ms late, pipe round trip 131 ms).

## Kernel paths

**fork.** `uvmspace_fork()` used to share each resident page with two `pmap_enter()` calls:
two three-level table walks and a broadcast TLB invalidate with barriers per page, about
0.8 us a page. It now walks the parent's last-level tables directly, write-protects and marks
copy-on-write in place, copies the entries into the child, and flushes the parent's TLB once
per table (512 pages). Unmapping and exit clear a table at a time and free the frames in
batches after one flush, never before the TLB has forgotten them.

| Measurement (board) | Before | After |
|---|---|---|
| fork + wait, small C process | 143 us | 43 us |
| fork + wait, 384 MiB touched | 79.0 ms | 13.9 ms |
| mmap + touch + munmap, 64 MiB | 25.1 ms | 20.4 ms |
| crux unoq fork + wait (crux is a big process) | 5187 us | 711 us |

The remaining ~140 ns a page is the page refcount and the two page-table entries, each a cache
miss; Linux pays the same per page. fork + exec + wait of `/usr/bin/true` from a small C
process: 126 us, p99 131 us.

Tried and dropped: zeroing new pages with `dc zva` instead of memset made no measurable
difference to the page fault (1030 vs 1067 ns), so it was not kept.

## eMMC

The driver moves the card from the firmware's bus mode (high speed, 8-bit SDR, 48 MHz) to
**HS400**: 192 MHz, double data rate, 8-bit (`sys/dev/sdmmc/sdhc_msm_speed.c`). The card side
is the JEDEC eMMC 5.1 sequence. The host side follows Qualcomm's sdhci-msm protocol:
- the clock comes from GCC, with the SDHCI divider at 0
- 1.8 V signalling, with the power-control event acknowledged
- CMD21 tuning of the DLL output phase (16 phases; the boot log shows which passed)
- HS400 DDR DLL calibration

If a mode fails, the driver falls back HS400 → HS200 → DDR52 → the firmware's mode. A mode
counts only when CMD13 reports the card in transfer state with no switch error and EXT_CSD
reads back identical at the new speed.

| Raw read (board) | Firmware HS 48 MHz | HS400 192 MHz |
|---|---|---|
| sequential, `crux unoq` | 43.5 MB/s | 248-249 MB/s (239.6 on 2026-12-19) |
| sequential, 8 CPU hogs | 43.3 MB/s | 248-250 MB/s (210.4 on 2026-12-19) |
| sequential, `dd bs=1m` 512 MiB | 43.6 MB/s | 188 MB/s |
| random 4K p50 / p99 | 263 / 331 us | 178 / 215 us |
| file write + `fsync` | 13.6-19.3 MB/s | 22.8-24.6 MB/s |

Checks done: the first 470 MiB of the disk hash the same read at HS400 and at the firmware's
HS (sha256). On top of that, at HS400:
- the 64-write DMA self-check passes
- swaptest writes 1.8 GiB of pages to swap and reads them back intact
- `fsck -n` of `/home` is clean

Boot options: `emmc=nocache` leaves the write cache off, `emmc=hs200` or `emmc=ddr52` caps the mode, and `emmc=keep` leaves the
firmware's mode. The PIO fallback (no DMA) is 6.4 MB/s at the firmware's clock. Long waits
sleep on the controller interrupt with the giant lock dropped, so a transfer does not hold a
CPU or the kernel.

## USB networking

Linux `cdc_ncm` host, 100 MiB of random data each way over TCP with `nc`, sha256 checked on
both ends (`tests/net/ncm-bench.sh`); USB 2.0 high speed carries about 45-53 MiB/s of payload:

| Direction | Throughput |
|---|---|
| host to board | 32-34 MiB/s |
| board to host | 37-40 MiB/s |

`crux unoq --peer` agrees: board to host 38.6-39.0 MiB/s, host to board 33.1-33.2 MiB/s
(2026-12-20). The NCM
endpoints use 16-TRB rings (from 24/12 MiB/s with single TRBs). SuperSpeed is blocked by the
board's ANX7625 (no OCM firmware), see `known-issues.md`.

## Compared with stock Linux (2026-12-20)

Same board, same crux source, back to back. Linux is Arduino's own kernel
(7.0.0-g122c2c22d838, `PREEMPT`, transparent huge pages `always`), booted once from the ESP
by `tools/linux-bench.sh` with udev, the NCM gadget and a RAM-only root; crux is the static
musl build. Neither system loads a cpufreq driver here, so both run at the firmware's clock;
the equal CPU scores (131-132) confirm it. Two runs each; ranges are run 1-run 2.

| Measurement | unoq | Linux | Ahead |
|---|---|---|---|
| ST / MT score | 131 / 426-430 | 132 / 428-430 | tie |
| STREAM add / triad | 3.27-3.30 / 3.07-3.10 GB/s | 3.67-3.70 / 3.46-3.49 GB/s | Linux 1.12× |
| syscall (getppid) | 293 ns | 333-352 ns | unoq 1.15× |
| pipe round trip | 6.3 us | 16.9-17.0 us | unoq 2.7× |
| fork + wait (crux) | 734-770 us | 239-244 us | Linux 3.1× |
| fork + wait, 256 MiB touched | 10.5-10.7 ms | 0.67 ms | Linux 16× |
| fork + exec + wait | 1025-1100 us | 1990-1995 us | unoq 1.9× |
| page fault, anonymous | 1071-1081 ns | 434-435 ns | Linux 2.5× |
| page fault, file, cached | 22.2-22.7 us | 0.79 us | Linux 28× |
| mmap + munmap 64 KiB | 3.7-3.8 us | 13.6-14.2 us | unoq 3.7× |
| wake lateness, 2 ms sleep, p50 | 1002 us (tick) | 59 us | Linux 17× |
| pipe round trip, 8 hogs | 7.9-8.1 us | 16.2-16.4 us | unoq 2.0× |
| UI frame (6 ms every 16 ms), 8 hogs | 6.5 ms, 0 of 300 missed | 12.6-14.1 ms, 80-96 missed | unoq |
| nice 10 vs nice 0 CPU share | 17% | 10% | Linux matches the nice weights |
| raw eMMC seq read / with hogs | 248-249 / 248-250 MB/s | 245 / 208-218 MB/s | unoq 1.0× / 1.15× |
| raw random 4K read p50 | 177-180 us | 213 us | unoq 1.2× |
| raw seq read, 64 KiB requests | 249 MB/s | 130 MB/s | unoq 1.9× |
| TCP board → host / host → board | 38.6-39.0 / 33.1-33.2 MiB/s | 42.8-43.5 / 29.4 MiB/s | Linux 1.11× / unoq 1.13× |
| 4 processes: getppid ops/s | 4.89 M | 4.63-4.67 M | unoq 1.05× |
| 4 processes: 1 MiB anon fault rounds/s | 8025-8033 | 2708-2720 | unoq 3.0× |
| 4 threads: 1 MiB anon fault rounds/s | 1348-1361 | 2042-2069 | Linux 1.5× |
| 4 processes: mmap + munmap ops/s | 301-305 k | 337-338 k | Linux 1.1× |
| 4 processes: fork + wait ops/s | 1169-1204 | 9887-9912 | Linux 8.3× |

Not comparable, so left out: file create/unlink, file write + `fsync`, 4K `fsync` and cached
64 KiB file reads ran on Linux's RAM root (`/tmp`) but on FFS on the eMMC under unoq. (The
cached read still says something: 178 MB/s from unoq's buffer cache against a 4.8 GB/s
memcpy is slow on any file system.)

Where Linux is ahead, and why:
- **File faults (28×), cached reads:** Linux maps page-cache pages straight into the process;
  unoq copies each page out of the buffer cache on every fault.
- **fork (3-16×), anonymous faults (2.5×), STREAM (1.12×):** transparent huge pages. A 256 MiB
  region is 128 2 MiB entries for Linux to copy at fork and 65 536 4 KiB entries for unoq;
  huge pages also zero 2 MiB per fault and miss the TLB less. Where crux maps and unmaps
  1 MiB at a time (no huge page fits), unoq is 3× faster.
- **Wake lateness (17×):** Linux programs the timer for the next deadline (high-resolution
  timers); unoq wakes sleepers on the next 1 ms tick.
- **SMP fork and threads:** fork runs under the giant lock, and threads of one process share
  one `vm_lock`.

How to rerun: `tools/linux-bench.sh <bench.sh> <outdir> crux libcomposite.ko u_ether.ko
usb_f_ncm.ko` with `tools/lxbench/crux-bench.sh` as the bench script (the modules come from
Arduino's linux-image package). Two traps found doing it: unoq's watchdog
stays armed into Linux (`bench-init` now loads `qcom-wdt`, which keeps petting it), and a
static musl crux pinned itself to one core after its single-thread tests (fixed in crux:
musl's `sysconf(_SC_NPROCESSORS_ONLN)` follows the affinity mask).

## Without the giant lock (branch `nogiant`, 2026-12-21)

Same board and evening, `crux unoq --peer` twice each: master `be1234b` against `nogiant`
`2f5518e`. The Linux column is the 2026-12-20 run above (not repeated).

| Measurement | master | nogiant | Linux |
|---|---|---|---|
| 4 processes: getppid ops/s | 4.98 M | 7.40 M (1.49×) | 4.63-4.67 M |
| 4 processes: mmap + munmap ops/s | 307-312 k | 1013-1033 k (3.3×) | 337-338 k |
| 4 processes: fork + wait ops/s | 1140-1179 | 3012-3288 (2.7×) | 9887-9912 |
| 4 threads: 1 MiB anon fault rounds/s | 1370-1400 | 4036-4172 (3.0×) | 2042-2069 |
| 4 processes: 1 MiB anon fault rounds/s | 8038-8298 | 8355-8583 | 2708-2720 |
| syscall (getppid) | 289 ns | 221-222 ns | 333-352 ns |
| file create + 4K + unlink, p50 | 70-88 us, growing | 38.5-39.3 us, flat | not comparable |
| wake lateness under 8 hogs, max | 481-504 us | 4.4-4.8 us | not recorded here |
| fork + wait (crux) | 764-802 us | 764-776 us | 239-244 us |
| page fault, file, cached | 2.19-2.21 us | 2.36 us (7% slower) | 0.79 us |
| cached 64 KiB reads | 2385 MB/s | 2140-2154 MB/s (10% slower) | 1890 MB/s |
| raw seq read | 160-236 MB/s | 158-191 MB/s | 245 MB/s |
| raw seq read, 64 KiB requests | 155 MB/s | 179-181 MB/s | 130 MB/s |
| TCP board → host | 37.5-38.1 MiB/s | 37.9 (one run 24.3) | 42.8-43.5 MiB/s |

Raw sequential reads were 248 MB/s on 2026-12-20; master is down too, so it is not this
branch, but the cause is not known. The 24.3 MiB/s TCP run is one of eight on this branch
(the rest 37.4-39.0), also unexplained.

The benchmark found three bugs, all fixed on the branch:
- `wait4` stalled 1 s when several children died together (since nogiant step 2): the
  reaper missed the wakeup. `tsleep_unless()`; `tests/wait/reaptest`. It showed up as a
  nice-10 share of 38-58%.
- create + unlink got slower with every cycle until reboot (master too): discarded buffers
  stayed in the cache's hash and tree. `tests/fs/churntest`.
- the FFS fragment search began at block 0 of the group; it now starts at `cg_frotor`
  (65 → 32 us per cycle in churntest).

## Storage (branch `nogiant`, 2026-12-21)

Before is `2f5518e`, after is the storage change on top of it; same board, `crux unoq`
twice before and three times after, the file read and the `sync` with `dd` (128 MiB,
/home unmounted and mounted again before the read).

| Measurement | before | after |
|---|---|---|
| file write 64 MiB + fsync | 24.3-24.4 MB/s | 91-99 MB/s |
| `sync` of a 128 MiB file | 4.23 s | 2.3 s |
| file read, not cached | 107 MB/s | 234-241 MB/s |
| 4K write + fsync, p50 | 1214 us | 889-1100 us |
| raw seq read | 158-191 MB/s | 237-238 MB/s |
| raw seq read, 64 KiB requests | 179-181 MB/s | 244-245 MB/s |
| file read, cached, 64K | 2140-2154 MB/s | 2222 MB/s |

What changed:
- Dirty buffers are kept in disk order and adjacent ones leave as one command (up to
  256 KiB). They used to go out one 16 KiB block at a time, newest first.
- File reads fetch adjacent blocks the same way, ahead of a sequential reader.
- The eMMC's 512 KiB write cache is on. `fsync`, `sync`, unmount, reboot and the 5 s syncer
  end with a cache flush. `emmc=nocache` leaves it off.

The raw reads did not change in the driver. crux reads the area just past 1 GiB, which read
at 185 MB/s while the rest of the card gave 244-253; the later runs no longer show it. The
likely reason is the state of the flash there, not measured further.

Bugs found on the way (`tests/fs/storetest` covers the first three):
- Shortening a file whose last block was only in memory lost the part that stays.
- A block freed while the syncer had it queued could be written after its reuse.
- `fsync` returned while the syncer was still writing some of the blocks, and never
  reported a write error.

## fork and memory (branch `nogiant`, 2026-12-22)

Before is `4255e6e`. Same board, `crux unoq`; one full run after. Linux is the 2026-12-20 run.

| Measurement | before | after | Linux |
|---|---|---|---|
| fork + wait (crux) | 767 us | 174 us | 239-244 us |
| fork + wait, 256 MiB touched | 10.9 ms | 0.20 ms | 0.67 ms |
| fork + exec + wait | 1061 us | 310 us | 1990-1995 us |
| page fault, anonymous | 1053-1077 ns | 425 ns | 434-435 ns |
| page fault, file, cached | 2293 ns | 419 ns | 790 ns |
| 4 processes: fork + wait ops/s | 3012-3304 | 15335 | 9887-9912 |
| 4 processes: 1 MiB anon fault rounds/s | 8397 | 9288 | 2708-2720 |
| 4 threads: 1 MiB anon fault rounds/s | 4033 | 6955 | 2042-2069 |

What changed:
- **fork shares page tables** (`pmap_share`, `pmap_unshare`). Parent and child point to the
  same L3 table, 2 MiB of address space each, read-only through the L2 entry. The first fault
  that has to change a table gives the process its own copy, or the table itself when the
  other side is gone. A 2 MiB block with shared memory or the signal page in it (the stack's
  block) is still copied page by page.
- **Several zeroed pages per fault** (`zero_around`): up to 16 when a process touches memory
  in order. Memory touched here and there still gets one page per fault.
- **File faults map the buffer cache's pages** (`vop_getpages`) read-only and copy-on-write
  instead of copying them. A buffer whose pages are mapped gets new memory before it holds
  another block. The last, partial page of a file is still copied.

The cost moves to the first write after a fork: one table copy per 2 MiB, then
the usual copy per page.

Two bugs, one old and one new:
- Old: a page that was read-only at fork and made writable later with `mprotect` was shared
  between parent and child for writing. `tests/mem/forktest` fails on `4255e6e` for it.
- New, fixed before the commit: a fault looked up its PTE before the table was unshared.
  When the child exited in between, the pointer led into another process's table. It crashed
  one `glocktest` run in QEMU and then none of 6. With random delays in that window it
  crashed in the first run, and the fixed kernel passed 11 of 11 with more delays added.
  forktest does not catch this one, even with the delays; glocktest does.

## Beating Linux everywhere: what has to change

Every row where Linux is ahead, the change that closes it, and roughly how big it is.
Ordered by gap size per unit of work.

| Gap (Linux ahead) | Change | Size |
|---|---|---|
| Cached file reads 10×, file faults 28× | **Buffer cache sized by its byte budget** (it was capped at 2048 buffers = 32 MiB, so a 32 MiB file missed on every block). **Done (master, 2026-12-21):** reads 178 → 2335 MB/s (Linux 1890), file faults 22.5 → 2.2 us, with whole-page buffer data, the pagedaemon shrinking the cache and clustered direct swap I/O | done |
| Wake lateness 17× | **Exact sleep deadlines**: the timer is programmed (absolute compare) for the earlier of the next tick and the earliest sleeper; `nanosleep` wakes at its deadline instead of the next tick. **Done for `nanosleep` (master, 2026-12-21):** 2 ms sleep late by 2.7 us idle, 3.2 us under 8 hogs (p50; was 1002 us, Linux 59 us). Still to do: `poll`/`select`/`kevent` timeouts | small (rest) |
| ~~File faults (remaining 3×)~~ **done on `nogiant`** | **Map buffer pages into processes** instead of copying them: buffer data is now page-aligned whole pages, so a read-only file fault can map the buffer's page directly (refcounted, so evicting the buffer doesn't free a mapped page). This is Linux's page cache in miniature | medium |
| ~~fork + wait 3× (crux)~~ **done on `nogiant`** by sharing page tables instead | **Skip clean file pages at fork**: the child faults text and read-only data back in from the cache instead of fork copying every PTE (Linux does this for shared file mappings). Written and merged, but **off** (`fork_skip_clean = 0`): with 2.2 us file faults the child's text faults cost more than the skipped PTEs (board: fork + wait 752 → 912 us, fork + exec 1036 → 1187 us with it on). Turn on after the row above | small, waits on page mapping |
| ~~Anonymous fault 2.5×, fork 256 MiB 16×~~ **done on `nogiant`** without large pages; STREAM 1.12× | **Large pages for anonymous memory**: 2 MiB block mappings for big aligned regions (one entry to copy at fork, one fault per 2 MiB, fewer TLB misses), split on partial munmap/mprotect, COW and swap-out. A cheaper first step: anonymous fault-around (zero and map 16 pages per fault) for most of the fault gap | large (first step small) |
| ~~4 threads faulting 1.5×~~ **done on `nogiant`** | **Faults take the address-space lock shared**: `vm_lock` becomes a reader/writer lock (faults read, map changes write) with a lock per page-table page for PTE updates | medium |
| ~~fork 8×; mmap 1.1×~~ **done on `nogiant`** | **fork, mmap and munmap off the giant lock**: they need only the address-space lock and the process table lock | medium |
| getppid scaling (2.86× vs 3.97×; 3.8× on `nogiant`) | **Giant-free system call entry** for calls marked MP-safe | small |
| TCP board → host 1.11× | NCM transmit: more datagrams per transfer block, fewer interrupts | small |
| nice 10 share (17% vs 10%) | The weights already are Linux's table; nice + BORE burst score is clamped at 19, so a nice-10 CPU hog with a burst penalty hits the floor and its distance to nice 0 shrinks. Extend the weights past 19 instead of clamping | small |

Already ahead and worth keeping ahead: syscalls, pipes (2.7×), mmap (3.7×), exec (1.9×),
raw eMMC (1.2-1.9×), UI frames under load, TCP host → board. The comparison misses file
create/write/fsync (Linux ran on a RAM root); a fair one needs a disk file system under
Linux, which the board has no spare partition for.

## Landed 2026-12-21 (buffer cache, exact sleeps)

Branches `bufcache` and `hrtimer` are merged into `master` and promoted to `good.efi` after
these board checks:

- `bufcache` try boot: `swaptest 1800` 13/13 in 7 min 16 s (it failed on this branch before
  clustered pageout), `smpstress` all PASS, `filemaptest /home 2400` 0 failed, `/home`
  checksum unchanged across the runs.
- `crux unoq --peer`: cached 64 KiB reads 2335 MB/s, file faults 2.2 us, 4K `fsync`
  p50 915-1260 us, p99 3.4-8.8 ms. A run straight after the 4 GB of swap and filemap
  writes showed p99 228 ms / max 458 ms; the next run was back to 3.7 ms, so that tail is
  the card collecting garbage, not the kernel. Benchmark right after heavy writes only with
  that in mind.
- `hrtimer` on top: wake lateness (2 ms sleep) p50 1002 us → 2.7 us idle and 3.2 us
  under 8 hogs, UI frames 6507 → 6000 us p50. Everything else unchanged.
- Fork skipping clean file pages lost on the board (fork + wait 752 → 912 us); an A/B with
  the knob at 0 put fork back at 766 us with the wake gain intact, so it ships off. QEMU
  (TCG) didn't show this, because there every path is slow alike.

What these changes are:
- `MAXBUFS` 2048 → 32768, hash 1024 → 16384 buckets (`sys/kern/vfs_bio.c`).
- `bflush` walks the free list from the MRU end and stops after `ndirty` dirty buffers
  (`fsync` used to walk every cached buffer).
- Buffer data are whole buddy blocks (`bdata_order`); `malloc` added a 16-byte header, so a
  16 KiB block took 32 KiB.
- `buf_shrink()`: the pagedaemon frees idle clean buffers (oldest first, floor 8 MiB) before
  it scans processes.
- `vop_bmap` (new optional vnode op, FFS: `ffs_vbmap`) and direct swap I/O: `swapon` maps
  every slot of a swap file to its disk block once; pages go to the disk with a private
  buffer, not through `vn_rdwr`.
- Clustered pageout: up to 32 victims are copied into a 128 KiB bounce buffer and written as
  one request per run of disk-contiguous slots. One-page synchronous writes were what made
  `swaptest 1800` run out of memory with the bigger cache.
- `uvm_page_alloc_wait` prints free pages, cache size, swap slots and pageouts when it gives
  up (the SIGSEGV path).
- Exact sleep deadlines: `tsleep_until`, `sched_hrexpire`, absolute `cntv_cval` programming
  in `agtimer.c`; `nanosleep` uses it.
- `fork_skip_clean` (`ATTR_SW_FCLEAN` in a vnode entry), default 0.

## SMP scaling

`crux unoq`'s [SMP] rows run the same operation in 1 and in 4 processes (or threads) and
compare throughput. Two runs on 2026-12-20 gave the same ratios to two digits:

| Operation | 1 → 4 | Why |
|---|---|---|
| CPU work (MT score vs ST × 4) | 3.26-3.29× | no kernel involvement |
| syscall `getppid` | 2.86× | the syscall path still takes the giant lock briefly |
| anonymous faults, 4 processes | 2.46× | each process has its own `vm_lock` |
| mmap + munmap 64 KiB | 1.15-1.17× | map changes run under the giant lock |
| fork + wait | 0.89-0.90× | fork runs under the giant lock; adding CPUs costs |
| anonymous faults, 4 threads of one process | 0.41× | all four contend for one `vm_lock` |

(An earlier run the same afternoon, without `--peer` and on a freshly booted board, gave 2.44×
for `getppid` and 2.31× for faults; the rest matched.)

## Known slow paths

What `crux unoq` shows is slow, worst first.

1. **Threads faulting in one process.** 0.41× with 4 threads: one `vm_lock` per address
   space serializes them (see SMP scaling). Fork (0.9×) and mmap (1.15×) are held back by the
   giant lock the same way.
2. **File-mapping faults.** 22-23 us per page with the file cached: there is no page cache, so
   each fault copies the data out of the buffer cache into a fresh page (fault-around reads up
   to 64 KiB per fault). An anonymous fault is about 1.1 us.
3. **fork + exec.** 1025-1100 us from crux (a large process), up from 872 us on 2026-12-19;
   see Current numbers.
4. **Page fault.** 1.1 us per anonymous page (exception, map lookup, table walks, zeroing);
   about what Linux takes on an A53.
5. **eMMC writes.** 91-99 MB/s write + `fsync` with merged commands (see Storage); random 4K
   reads (178 us at queue depth 1) are the card's own latency. Command
   queueing (CQE, which the device tree allows) would overlap requests.

Isolating one path: this C program (built with `tools/xcc`) is how the fork cost was pinned
down (79 ms before the fork change, 13.9 ms after):

```c
size_t l = 384 << 20;
char *p = mmap(0, l, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
memset(p, 1, l);
/* time fork() + child _exit(0) + waitpid() */
```
