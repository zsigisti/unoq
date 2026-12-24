# Performance

The tables compare unoq with the Linux that Arduino ships, losses included.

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

## unoq and Linux today: crux (2026-12-22)

Same board, same day. unoq is `d780c60`, the default build, three full runs of
`crux unoq --peer`. Linux is Arduino's own kernel (7.0.0-g122c2c22d838), booted once from a
RAM-only root by `tools/linux-bench.sh`, two runs. The median comes first and the range in
brackets. The last column compares medians (for Linux, the middle of its two runs); under
3 % is a tie.

| Measurement | unoq | Linux | Ahead |
|---|---|---|---|
| CPU score, 1 thread | 131 (130-131) | 131-132 | tie |
| CPU score, 4 threads | 380 (377-432) | 428-430 | unclear, see below |
| STREAM copy | 4.82 GB/s (4.74-4.83) | 4.62-4.86 GB/s | tie |
| STREAM scale | 4.52 GB/s (4.51-4.63) | 4.39-4.90 GB/s | tie |
| STREAM add | 3.22 GB/s (3.20-3.24) | 3.60-3.67 GB/s | Linux 1.13× |
| STREAM triad | 3.05 GB/s (2.98-3.05) | 3.42-3.46 GB/s | Linux 1.13× |
| system call (getppid) | 221 ns | 330-334 ns | **unoq 1.50×** |
| pipe round trip | 6.8 us | 17.0 us | **unoq 2.5×** |
| pipe round trip, 8 CPU hogs | 9.0 us (7.8-9.2) | 16.5 us | **unoq 1.8×** |
| fork + wait | 176 us (172-177) | 242-244 us | **unoq 1.38×** |
| fork + wait, 256 MiB touched | 213 us (204-214) | 646-657 us | **unoq 3.1×** |
| fork + exec + wait | 318 us (310-318) | 1345-1351 us | **unoq 4.2×** |
| page fault, anonymous | 424 ns | 430-431 ns | tie |
| page fault, cached file | 449 ns (448-481) | 796-803 ns | **unoq 1.8×** |
| 2 ms sleep wakes late, idle | 2.5 us (2.4-2.6) | 59.8 us | **unoq 24×** |
| 2 ms sleep wakes late, 8 hogs | 3.2 us (2.9-3.3) | 58.9 us | **unoq 18×** |
| UI frame (6 ms of work every 16 ms), 8 hogs | 6.0 ms, 0 of 300 missed | 14.1 ms, 69-102 missed | **unoq 2.3×** |
| raw eMMC sequential read | 226 MB/s | 233 MB/s | Linux 1.03× |
| same, 8 CPU hogs | 211 MB/s (211-213) | 208-213 MB/s | tie |
| raw eMMC, 64 KiB requests | 251 MB/s | 136 MB/s | **unoq 1.8×** |
| raw eMMC, random 4 KiB | 179 us | 214 us | **unoq 1.20×** |
| cached file read, 64 KiB | 2283 MB/s (2245-2287) | 1869-1874 MB/s | **unoq 1.22×** |
| TCP over USB, board to host | 38.8 MiB/s (37.8-40.3) | 43.5 MiB/s | Linux 1.12× |
| TCP over USB, host to board | 33.0 MiB/s | 29.1-29.5 MiB/s | **unoq 1.13×** |
| 4 processes: getppid | 5.83 M/s (5.78-7.13) | 4.6 M/s | **unoq 1.27×** |
| 4 processes: 1 MiB of anonymous faults | 9497/s (9038-9504) | 2720/s | **unoq 3.5×** |
| 4 threads: 1 MiB of anonymous faults | 6841/s (6836-6909) | 2136-2162/s | **unoq 3.2×** |
| 4 processes: mmap + munmap | 773 k/s (768-975) | 337 k/s | **unoq 2.3×** |
| 4 processes: fork + wait | 12556/s (12398-15463) | 9542-9871/s | **unoq 1.29×** |

Two of the three runs came right after ten minutes of full load, and everything on 4 cores was
12-20 % slower in them. The third, after a rest, gave the high ends of the ranges (432 for the
CPU score; earlier runs gave 424-433). Heat is the likely reason, not confirmed: there is no
temperature sensor driver. A reboot made no difference. The Linux runs did not show it.

Not comparable, so left out: file create, write and `fsync` in crux ran on Linux's RAM root
but on the eMMC under unoq. The disk table below covers files. The cached file read is on
FFS under unoq and in RAM under Linux.

## Real programs (2026-12-22)

The same program versions, compiled by the same clang with the same options, on the same data,
run by the same script (`tools/realapps/`): zstd, Lua 5.4, tcc, git, SQLite, Redis and dash.
Each is linked statically with its system's own libc: OpenBSD's on unoq, glibc on Linux. `tar`
is each system's own program, OpenBSD's against GNU's, so that row does not compare kernels
alone. unoq is `d780c60`. The outputs are checked (zstd's
round trip, file counts, the cloned commit, SQLite's integrity check), and a run with a wrong
result is dropped.

Medians over two passes, usually of three runs each; the range is given when it is wider than
10 %. Under 3 % is a tie, and so is under 10 % when the two ranges overlap. Where they
overlap with a bigger gap it says "unclear" and who is likely ahead. The raw results are in `docs/perf-data/`.

**In RAM (tmpfs on both)**

| Program | unoq | Linux | Ahead |
|---|---|---|---|
| zstd -3, 30 MB | 1.22 s | 1.25 s | tie |
| zstd -10, 4 threads | 3.45 s | 3.00 s | Linux 1.15× |
| zstd decompress | 250 ms | 267 ms | **unoq 1.07×** |
| Lua: trees, sort, strings, floats | 3.74 s | 2.96 s | Linux 1.27× |
| compile SQLite (tcc, one file) | 406 ms | 349 ms | Linux 1.16× |
| compile Lua 3 times, 1 job | 832 ms | 918 ms | **unoq 1.10×** |
| compile Lua 3 times, 4 jobs | 398 ms | 385 ms | tie |
| shell script, 500 programs and 500 `$(...)` | 725 ms | 1.11 s | **unoq 1.53×** |
| git add + commit, Redis source | 1.58 s | 1.73 s | **unoq 1.10×** |
| git status | 342 ms | 336 ms | tie |
| git clone | 2.74 s | 2.77 s | tie |
| git gc | 2.43 s | 2.45 s | tie |
| git grep | 70 ms (65 ms-76 ms) | 63 ms (59 ms-72 ms) | unclear, Linux likely |
| SQLite speedtest1, size 20 | 5.93 s | 5.31 s | Linux 1.12× |
| SQLite, 1000 inserts, a transaction each | 164 ms | 204 ms | **unoq 1.24×** |
| untar 30 MB (system tar) | 76 ms | 170 ms | **unoq 2.23×** |
| Redis SET | 40 157/s | 25 592/s | **unoq 1.57×** |
| Redis GET | 40 211/s | 25 543/s | **unoq 1.57×** |
| Redis LPUSH | 41 299/s | 25 559/s | **unoq 1.62×** |
| Redis LRANGE 100 | 6 747/s | 10 855/s | Linux 1.61× |
| Redis SET, 16 per request | 101 217/s | 169 924/s | Linux 1.68× |
| Redis GET, 16 per request | 127 962/s | 200 200/s | Linux 1.56× |
| Redis: pause when a save starts (150 MB+) | 1.0 ms | 11.0 ms (10.8 ms-12.1 ms) | **unoq 10.75×** |

**On the eMMC (FFS on unoq, ext4 on Linux)**

| Program | unoq | Linux | Ahead |
|---|---|---|---|
| compile Lua 3 times, 1 job | 852 ms | 965 ms (938 ms-1.41 s) | **unoq 1.13×** |
| compile Lua 3 times, 4 jobs | 406 ms | 400 ms | tie |
| shell script, 500 programs and 500 `$(...)` | 725 ms | 1.18 s (1.11 s-1.24 s) | **unoq 1.63×** |
| git add + commit, Redis source | 2.65 s (2.46 s-4.93 s) | 2.30 s (2.09 s-3.52 s) | unclear, Linux likely |
| git status | 355 ms | 351 ms (350 ms-1.04 s) | tie |
| git clone | 5.11 s (4.74 s-6.25 s) | 3.31 s (2.87 s-5.48 s) | unclear, Linux likely |
| git gc | 3.20 s | 3.09 s (2.91 s-3.26 s) | tie |
| git grep | 72 ms (68 ms-78 ms) | 66 ms (63 ms-73 ms) | tie |
| SQLite speedtest1, size 20 | 20.35 s | 15.39 s (13.97 s-17.76 s) | Linux 1.32× |
| SQLite, 1000 inserts, a transaction each | 8.33 s (6.97 s-8.41 s) | 6.72 s (5.36 s-6.97 s) | unclear, Linux likely |
| untar 30 MB (system tar) | 494 ms | 269 ms | Linux 1.83× |
| untar 30 MB + sync | 874 ms (808 ms-894 ms) | 2.03 s (608 ms-2.15 s) | unclear, unoq likely |
| remove the tree + sync | 60 ms (51 ms-70 ms) | 145 ms | **unoq 2.41×** |
| git status, nothing cached | 710 ms | 802 ms | **unoq 1.13×** |
| git grep, nothing cached | 432 ms | 223 ms | Linux 1.94× |
| read 30 MB, not cached | 145 ms | 128 ms | Linux 1.13× |

On the eMMC, the results vary a lot from run to run, on both systems. Linux used ext4 on the
blocks of a file that unoq lent it, so both were on the same card.

### Where Linux wins, and why

- **zstd, before 2026-12-22:** a compiler default. clang's OpenBSD target reads unaligned words
  one byte at a time. Building with `-munaligned-access` took zstd -3 from 1.64 to 1.22 s and
  decompression from 466 to 250 ms, level with or ahead of Linux. With 4 threads at -10 Linux
  is still ahead; not looked into yet.
- **Lua:** OpenBSD's hardened `malloc`. With a plain test allocator the same program took
  2.64 s, against 2.94-2.97 s on Linux and 3.8 s with OpenBSD's `malloc`. The hardening is a
  security feature and stays on.
- **Huge pages are not the reason.** Linux with transparent huge pages off gave the same Lua,
  zstd and SQLite times.
- **Pipelined Redis, `LRANGE`, SQLite, tcc:** not measured separately. They do much work
  per system call, so `malloc` and the C library probably matter most.
- **Unpacking files and SQLite on the eMMC, `git grep` with nothing cached:** not looked into yet.
- **STREAM add and triad, TCP from board to host:** cause not confirmed.

### How to rerun

```sh
export RA_WORK=<empty directory>
tools/realapps/fetch.sh                 # sources, a static glibc, test data
tools/realapps/build.sh unoq            # and: build.sh linux
tools/realapps/unoq-run.sh              # on the board
LXB_OVERLAY=<tree> tools/linux-bench.sh tools/realapps/lxapps.sh <outdir>
tools/realapps/table.py <unoq results> -- <Linux results>
```

The Linux boot leaves the installed system alone: its root is in RAM. For crux use
`tools/lxbench/crux-bench.sh` instead. Two traps: unoq's watchdog stays armed into Linux
(`bench-init` loads `qcom-wdt`, which keeps petting it), and a static musl crux pinned itself
to one core after its single-thread tests (fixed in crux).

# How it got here

One section per change, with the numbers of that day. For today's, see the tables above.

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

## Without the giant lock (2026-12-21)

Same board and evening, `crux unoq --peer` twice each: master `be1234b` against `nogiant`
`2f5518e`. The Linux column is from 2026-12-20.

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

## Storage (2026-12-21)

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

## fork and memory (2026-12-22)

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

## The second round against Linux (2026-12-23 and 24)

Each number is from the board, on the day of the change, against the kernel or library just
before it.

| Change | What it did |
|---|---|
| `malloc` with a cache per thread, chunks handed out in short runs | malloc + free 511 → 114 ns |
| Sleepers found by channel; `poll` wakes on its own events only | 1000 SQLite inserts 337 → 138 ms (RAM) |
| 2 MiB mappings for big anonymous memory | zstd -10, 4 threads 3.45 → 2.89 s |
| `clock_gettime` without a system call | 212 → 49 ns |
| Mutexes inline when nobody else wants them | speedtest1 5.43 → 5.0 s (RAM) |
| Whole blocks written without reading them first | untar of 30 MB 494 → 104 ms (eMMC) |
| DMA straight to the buffers, read-ahead in a thread, only changed 4 KiB pages written | 1000 inserts 4.8 → 3.1 s, 30 MB uncached 140 → 112 ms (eMMC) |
| Overlapping reads through the eMMC's command queue | `git grep`, nothing cached 426 → 209 ms |
| A woken thread does not wait for a clock tick | raw reads next to 8 CPU hogs 158-212 → 263 MB/s |
| TCP stops growing its window while our own queue is deep | upload over USB 41.8 → 43.3 MiB/s |
| Big mappings start on alternating pages | STREAM add 3.45 → 3.69, triad 3.28 → 3.50 GB/s |
| `fstrim`, once a day | small write after a pause 55-60 → 1-2 ms |
| Name cache without a lock, a last `close` or `stat` that has nothing to do costs one mutex | `git status` 20 → 15.5 ms (eMMC) |

**What `malloc` gave up.** OpenBSD puts every chunk in a random place. Ours takes about 16 at a
time in a short run whose start, direction and step are random. Checks for double and bogus
frees, bookkeeping away from the chunks and random reuse are still there; filling freed memory
is not. sshd and the other network daemons, `login` and `su` keep all of OpenBSD's checks.

**The card's slow mode.** An eMMC only knows that a block is free when it is told. unoq never
told it, so the card took everything ever written for live data. After about 300 ms without
work it began to clean up, and each small write then took 52-57 ms instead of 0.4-0.9. `rc` now
runs `fstrim -a` ten minutes after boot and once a day. It stops the file system for up to
130 ms at a time on `/home`, and once for 1 s on `/`. Both systems get slower on a card in that
state, so **compare them only on a card that was trimmed before both**.

**`git status` in the results of 2026-12-22 was wrong for both systems.** Neither had its clock
set. git then takes every file for newer than its index and reads them all: 336 ms instead of
about 15.

## A lost-memory bug the benchmark found (2026-12-22)

One `git clone` in 36 failed. `mmap` with `MAP_FIXED | __MAP_NOREPLACE` checked that the range
was free before it took the address-space lock, and mapped it afterwards. Another thread's
`mmap` could get the range in between, and its memory was then thrown away. OpenBSD's
`realloc()` grows blocks that way, so threads lost each other's data: about 8 % of
`git pack-objects` runs crashed or read a wrong object. The check has been racy since `mmap`
left the giant lock. Fixed in `d780c60` (122 runs without a failure); `tests/mem/thrmemtest`
fails on the old kernel within seconds.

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

## Still to do

- `poll`, `select` and `kevent` timeouts end on the 1 ms tick; only `nanosleep` has exact deadlines.
- nice 10 gets a larger share than Linux gives it (17 % against 10 %, 2026-12-20), because
  nice plus the burst penalty is clamped at 19.
- Writes do not go through the eMMC's command queue, only reads do.
