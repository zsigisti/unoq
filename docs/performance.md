# Performance

**The CPU ran at 1.61 GHz in every measurement here,** on both systems. Since 2026-12-27 unoq sets
it to 2.0 GHz. The same kernel then scores 166 instead of 140 with one thread in crux, and 514
instead of 458 with four. The tables are not measured again yet.

The tables compare unoq with the Linux that Arduino ships, losses included. Hardware, features,
security and reliability are compared in [linux.md](linux.md).

Everything here was measured on the board (Arduino UNO Q: Qualcomm QRB2210, 4 × Cortex-A53,
2 GB RAM, eMMC, USB 2.0 to a Linux host) unless it says QEMU. Each section says how to
reproduce it.

## How to measure

| Tool | What | Where |
|---|---|---|
| `crux unoq` | the board benchmark: CPU, memory, kernel paths, scheduler under load, raw eMMC, USB link. ~2 min; `--quick` ~20 s | [CRUCIBLE](https://github.com/zsigisti/crucible), `docs/unoq.md` there. Build it with `tools/rust/build.sh <crucible checkout>` |
| `crux peer` | host side of `crux unoq --peer 10.0.0.1:5201` | run on the host; the host needs `10.0.0.1/24` on the `cdc_ncm` interface |
| `schedtest` | scheduler: latency, pipe round trip, fairness, nice, scaling, load average, UI frames; `-B 0\|1` switches BORE | `tests/sched/schedtest.c`, in the base image |
| `vmstat` | interrupts, switches, system calls and page faults per second (`-w 1`); `-i` interrupts per CPU and device, `-f` forks | base image, OpenBSD's |
| `waitstat [command]` | how long woken threads waited for a CPU, and the locks where most time was lost, since the start or while the command ran. `tools/ksym.py` on the build host turns its kernel addresses into functions | base image |
| `regtest [seconds]` | floating point registers and thread pointers survive switches, sleeps, forks and signals (correctness) | base image |
| `intrload [seconds [command]]` | what each CPU did meanwhile, and how long each device's interrupt handler ran | base image |
| `preempttest [seconds]` | how late 2 ms sleeps end while every CPU is in long system calls; `off`, `on`, `stress` set kernel preemption | base image |
| `strtest` | libc mem/str functions, every size and alignment (correctness) | base image |
| `tests/net/ncm-bench.sh [MiB]` | USB NCM throughput with `nc`, sha256 checked both ends | host |

crux is a general benchmark; nothing in it knows about unoq except that its board mode reads the
kernel's `hz` and the BORE switch to print them. Kernel changes are judged by the same tests
run on Linux, and by small C programs that isolate one path (examples below).

## unoq and Linux today: crux (2026-12-24)

Same board, same day, the same freshly trimmed eMMC. unoq is `56c9363`, the default build, three
full runs of `crux unoq --peer` after the programs below. Linux is Arduino's own kernel
(7.0.0-g122c2c22d838), booted once from a RAM-only root by `tools/linux-bench.sh`, two runs,
also after the programs. The median comes first and the range in brackets. Under 3 % is a tie,
and so is under 10 % when the two ranges overlap.

| Measurement | unoq | Linux | Ahead |
|---|---|---|---|
| CPU score, 1 thread | 131 | 132 | tie |
| CPU score, 4 threads | 431 (430-431) | 431 | tie |
| STREAM copy | 4.96 GB/s (4.88-5) | 4.68 GB/s | **unoq 1.06×** |
| STREAM scale | 4.85 GB/s (4.75-4.9) | 4.82 GB/s (4.78-4.86) | tie |
| STREAM add | 3.65 GB/s (3.59-3.67) | 3.625 GB/s (3.62-3.63) | tie |
| STREAM triad | 3.48 GB/s (3.44-3.48) | 3.42 GB/s | tie |
| system call (getppid) | 224 ns (223-224) | 333 ns | **unoq 1.49×** |
| pipe round trip | 5.1 us | 16.9 us | **unoq 3.31×** |
| pipe round trip, 8 CPU hogs | 6.2 us (6.2-6.6) | 16.2 us (16.1-16.3) | **unoq 2.61×** |
| fork + wait | 134 us (130-134) | 234 us (233-234) | **unoq 1.74×** |
| fork + wait, 256 MiB touched | 170 us (166-173) | 636 us (627-646) | **unoq 3.74×** |
| fork + exec + wait | 273 us (271-273) | 1 363 us (1 358-1 368) | **unoq 4.99×** |
| page fault, anonymous | 366 ns (366-367) | 430 ns (425-436) | **unoq 1.18×** |
| page fault, cached file | 523 ns (517-524) | 794 ns (791-798) | **unoq 1.52×** |
| mmap + munmap, 64 KiB | 2.3 us | 14.2 us | **unoq 6.17×** |
| 2 ms sleep wakes late, idle | 2.6 us (2.6-2.7) | 59.25 us (59.2-59.3) | **unoq 22.8×** |
| 2 ms sleep wakes late, 8 hogs | 3.1 us (3-3.1) | 58.85 us (58.8-58.9) | **unoq 19×** |
| UI frame (6 ms of work every 16 ms), 8 hogs | 5 998 us (5 998-6 003) | 13 200 us (12 300-14 100) | **unoq 2.2×** |
| UI frames missed, of 300 | 0 | 68 (66-70) | **unoq** |
| raw eMMC sequential read | 202 MB/s (201-238) | 154 MB/s | **unoq 1.31×** |
| same, 8 CPU hogs | 199 MB/s (199-200) | 169 MB/s (168-169) | **unoq 1.18×** |
| raw eMMC, 64 KiB requests | 188 MB/s (182-188) | 128 MB/s | **unoq 1.47×** |
| raw eMMC, random 4 KiB | 52.3 us (52.3-56.9) | 212 us | **unoq 4.05×** |
| cached file read, 64 KiB | 2 277 MB/s (2 275-2 280) | 1 946 MB/s (1 940-1 951) | **unoq 1.17×** |
| TCP over USB, board to host | 43.4 MiB/s (43.3-43.4) | 43.15 MiB/s (43.1-43.2) | tie |
| TCP over USB, host to board | 35.9 MiB/s | 34.95 MiB/s (34.9-35) | tie |
| 4 processes: getppid | 7 309 681/s (7 307 393-7 331 781) | 4 625 894/s (4 615 914-4 635 873) | **unoq 1.58×** |
| 4 processes: 1 MiB of anonymous faults | 9 562/s (9 535-9 718) | 2 744/s (2 738-2 751) | **unoq 3.48×** |
| 4 threads: 1 MiB of anonymous faults | 5 847/s (5 827-5 901) | 2 108/s (2 079-2 138) | **unoq 2.77×** |
| 4 processes: mmap + munmap | 1 547 615/s (1 524 256-1 559 967) | 346 424/s (338 353-354 495) | **unoq 4.47×** |
| 4 processes: fork + wait | 20 517/s (19 510-20 629) | 9 066/s (8 756-9 376) | **unoq 2.26×** |

Read these with care:

- **Raw eMMC, random 4 KiB** reads mostly free blocks here, and unoq's 52 us is the card
  answering for those without reading its flash. For blocks with data it is 178 us on unoq and
  211 us on Linux, **1.19×**. Linux takes 211 us for free ones, too: the limit is in its driver
  (`docs/perf-data/rand4k.txt`).
- **2 ms sleep wakes late.** By default Linux lets ordinary threads sleep up to 50 us longer
  (timer slack, to save power), so most of its 59 us is a setting. A program can change it with
  `PR_SET_TIMERSLACK`; crux does not, and it was not measured that way.
- **TCP over USB, board to host** is at the limit of the USB 2.0 link on both.
- **The CPU score and STREAM** measure the processor and the memory. A kernel can only get in
  the way there, and neither does.

Not comparable, so left out: file create, write and `fsync` in crux ran on Linux's RAM root
but on the eMMC under unoq. The disk table below covers files. The cached file read is on
FFS under unoq and in RAM under Linux.

## Real programs (2026-12-24)

The same program versions, compiled by the same clang with the same options, on the same data,
run by the same script (`tools/realapps/`): zstd, Lua 5.4, tcc, git, SQLite, Redis and dash.
Each is linked statically with its system's own libc: unoq's (OpenBSD's with
[our `malloc`](#the-second-round-against-linux-2026-12-23-and-24)), glibc on Linux. `tar`
is each system's own program, OpenBSD's against GNU's, so that row does not compare kernels
alone. The outputs are checked (zstd's round trip, file counts, the cloned commit, SQLite's
integrity check), and a run with a wrong result is dropped.

Medians over two passes, usually of three runs each; the range is given when it is wider than
10 %. The raw results are in `docs/perf-data/`.

**In RAM (tmpfs on both)**

| Program | unoq | Linux | Ahead |
|---|---|---|---|
| zstd -3, 30 MB | 1.22 s | 1.26 s | tie |
| zstd -10, 4 threads | 2.91 s | 3.05 s | **unoq 1.05×** |
| zstd decompress | 250 ms | 271 ms | **unoq 1.08×** |
| Lua: trees, sort, strings, floats | 2.86 s | 2.94 s | tie |
| compile SQLite (tcc, one file) | 346 ms | 348 ms | tie |
| compile Lua 3 times, 1 job | 756 ms | 914 ms | **unoq 1.21×** |
| compile Lua 3 times, 4 jobs | 348 ms | 403 ms | **unoq 1.16×** |
| shell script, 500 programs and 500 `$(...)` | 680 ms | 1.11 s | **unoq 1.63×** |
| git add + commit, Redis source | 1.21 s | 1.55 s | **unoq 1.28×** |
| git status | 14.3 ms (12.5 ms-14.9 ms) | 14.3 ms | tie |
| git clone | 2.61 s | 2.82 s | **unoq 1.08×** |
| git gc | 2.34 s | 2.49 s | **unoq 1.06×** |
| git grep | 56 ms (55 ms-61 ms) | 70 ms | **unoq 1.25×** |
| SQLite speedtest1, size 20 | 4.96 s | 5.31 s | **unoq 1.07×** |
| SQLite, 1000 inserts, a transaction each | 128 ms | 204 ms | **unoq 1.60×** |
| untar 30 MB (system tar) | 71 ms | 134 ms | **unoq 1.89×** |
| Redis SET | 52 185/s | 25 381/s | **unoq 2.06×** |
| Redis GET | 51 914/s | 25 381/s | **unoq 2.05×** |
| Redis LPUSH | 51 847/s | 25 462/s | **unoq 2.04×** |
| Redis LRANGE 100 | 12 674/s | 10 861/s | **unoq 1.17×** |
| Redis SET, 16 per request | 192 678/s | 168 000/s | **unoq 1.15×** |
| Redis GET, 16 per request | 239 808/s | 198 119/s | **unoq 1.21×** |
| Redis: pause when a save starts (150 MB+) | 0.9 ms | 10.9 ms | **unoq 12.71×** |

**On the eMMC (FFS on unoq, ext4 on Linux)**

| Program | unoq | Linux | Ahead |
|---|---|---|---|
| compile Lua 3 times, 1 job | 764 ms | 959 ms | **unoq 1.25×** |
| compile Lua 3 times, 4 jobs | 354 ms | 412 ms | **unoq 1.17×** |
| shell script, 500 programs and 500 `$(...)` | 680 ms | 1.16 s (1.10 s-1.23 s) | **unoq 1.71×** |
| git add + commit, Redis source | 1.32 s | 1.81 s | **unoq 1.37×** |
| git status | 15.3 ms | 15.9 ms (15.0 ms-16.7 ms) | tie |
| git clone | 2.76 s (2.69 s-2.99 s) | 3.00 s | tie |
| git gc | 2.55 s (2.42 s-2.68 s) | 2.64 s | tie |
| git grep | 60 ms | 69 ms | **unoq 1.16×** |
| SQLite speedtest1, size 20 | 7.09 s | 7.91 s | **unoq 1.12×** |
| SQLite, 1000 inserts, a transaction each | 3.16 s | 5.39 s | **unoq 1.71×** |
| untar 30 MB (system tar) | 111 ms (105 ms-116 ms) | 223 ms | **unoq 2.01×** |
| untar 30 MB + sync | 497 ms | 677 ms (566 ms-708 ms) | **unoq 1.36×** |
| remove the tree + sync | 55 ms (46 ms-63 ms) | 137 ms | **unoq 2.51×** |
| git status, nothing cached | 55 ms (50 ms-56 ms) | 56 ms | tie |
| git grep, nothing cached | 209 ms | 221 ms | **unoq 1.06×** |
| read 30 MB, not cached | 113 ms | 121 ms | **unoq 1.07×** |

Linux used ext4 on the blocks of a file that unoq lent it, so both were on the same card. Its
`mke2fs` trimmed them first, and the card then had a minute of rest, as on unoq.

### Where Linux wins

Nowhere in these tables. The rows without a clear winner are those where the kernel has little
to do (compression, Lua, STREAM, `git status`, whose files are all in memory) or where the
hardware is the limit (TCP over USB). `git clone` and `git gc` on the eMMC vary from run to run,
and the ranges overlap.

Things to know before quoting this:

- unoq is made for this one board, and Linux for everything. The Linux here is what Arduino ships,
  with its settings, not a tuned one.
- unoq's FFS writes blocks in no particular order and relies on `fsck` after a power cut. ext4
  has a journal, which likely costs it some of the time in the disk table. `fsync` waits for the card
  on both.
- unoq's `malloc` randomises less than OpenBSD's (see
  [below](#the-second-round-against-linux-2026-12-23-and-24)).
- Not measured: anything on Wi-Fi, programs that need a GPU, more than 4 threads, long uptimes.

### How to rerun

```sh
export RA_WORK=<empty directory>
tools/realapps/fetch.sh                 # sources, a static glibc, test data
tools/realapps/build.sh unoq            # and: build.sh linux
/usr/sbin/fstrim -a; sleep 60            # on the board: a trimmed, rested card for both
tools/realapps/unoq-run.sh              # on the board
LXB_OVERLAY=<tree> tools/linux-bench.sh tools/realapps/lxapps.sh <outdir>
tools/realapps/table.py <unoq results> -- <Linux results>
tools/lxbench/crux-table.py <unoq results> -- <Linux results>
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
- With the boot option `preempt` a better thread also gets the CPU while the kernel is busy for
  somebody else. `preempttest`, all four cores reading `/dev/zero` 32 MB at a time, 2 ms sleeps:
  late by 3.2 ms in the median and 9.6 ms at worst without it, 0.005 and 0.04 ms with it. crux
  scores the same either way, except that forking on four cores at once is about 7 % slower. USB
  throughput is the same too.
- One run queue serves all four CPUs, under one lock, which makes the shares exact (8 equal hogs:
  1995 to 2002 ms each) but limits how often four CPUs can switch. Pairs of processes that pass one
  byte back and forth through pipes, all of them together: 275 000 round trips per second with one
  pair, 478 000 with two, 620 000 with four. It was 271 000, 432 000 and 499 000 before the
  floating point registers were saved and loaded outside the lock (2026-12-27); CPUs still spend
  about a quarter of their time waiting for it in this test. In a fork test it is 0.3 %.
- All device interrupts go to CPU 0, and that is enough. USB at full speed keeps it 10-14 % busy,
  the eMMC at 8 700 small reads per second 3 %. With the USB interrupt on CPU 1 and the eMMC's on
  CPU 2, both running at once, everything stayed the same: 36 MiB/s, 8 670 reads/s, and four busy
  threads got 361 % of the CPUs instead of 362.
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

**The command queue.** When several threads keep waiting for each other's reads, the driver
hands the card up to 16 requests at a time. Writes go through the queue too while it is on, and
the card does them first. Without that priority a write waits behind the reads for 8 ms. The
first four writes after a cache flush still go alone: that is a short `fsync`, and leaving the
queue once is quicker than waiting in it. `rwmix` measures both at the same time, here eight
threads reading 4 KiB at random and one writing 4 KiB pieces with an `fsync` after each round
(board, 2026-12-27, median of 3):

| Writes per `fsync` | Reads/s | Writes/s | `fsync` |
|---|---|---|---|
| 1 (512 bytes) | 932 → 885 | 293 → 294 | 3.4 → 3.4 ms |
| 20 | 1111 → 4967 | 839 → 762 | 23.2 → 26.1 ms |
| 500 | 1168 → 6368 | 943 → 1097 | 522 → 452 ms |

Writes with no reads next to them don't turn the queue on, and are as fast as before. The first
64 queued writes after a boot are read back and compared. Any error ends the queue until the
next boot, and the request is done again the ordinary way (`emmcctl injectw` tests that).

Boot options: `emmc=nocache` leaves the write cache off, `emmc=hs200` or `emmc=ddr52` caps the mode, and `emmc=keep` leaves the
firmware's mode. The PIO fallback (no DMA) is 6.4 MB/s at the firmware's clock. Long waits
sleep on the controller interrupt with the giant lock dropped, so a transfer does not hold a
CPU or the kernel.

## USB networking

Linux `cdc_ncm` host, 100 MiB of random data each way over TCP with `nc`, sha256 checked on
both ends (`tests/net/ncm-bench.sh`); USB 2.0 high speed carries about 45-53 MiB/s of payload:

| Direction | Throughput |
|---|---|
| host to board | 36.5 MiB/s |
| board to host | 43.5 MiB/s |

That is 2026-12-27, three runs, all the same. Before the CPU ran at 2.0 GHz it was 32-34 and
37-40, and `crux unoq --peer` agreed (2026-12-20: 33.1-33.2 and 38.6-39.0). The NCM endpoints
use 16-TRB rings (from 24/12 MiB/s with single TRBs). A frame is copied once on its way out,
from its mbufs into the USB block; until 2026-12-27 it was three times. That saved 5 % of the
CPU time of sending (2002 → 1899 ms for 300 MiB). SuperSpeed is blocked by the board's ANX7625
(no OCM firmware), see `known-issues.md`.

## Without the giant lock (2026-12-21)

Same board and evening, `crux unoq --peer` twice each: master `2ed8396` against `nogiant`
`f49db13`. The Linux column is from 2026-12-20.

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

Before is `f49db13`, after is the storage change on top of it; same board, `crux unoq`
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

Before is `787152a`. Same board, `crux unoq`; one full run after. Linux is the 2026-12-20 run.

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
  between parent and child for writing. `tests/mem/forktest` fails on `787152a` for it.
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
| Writes join that queue, ahead of the reads | 8 threads reading next to a long write-back 1168 → 6368 reads/s (eMMC) |
| A woken thread does not wait for a clock tick | raw reads next to 8 CPU hogs 158-212 → 263 MB/s |
| An idle CPU has no clock tick, and `poll`, the terminal thread and the modem thread wait for their event instead of looking 10 to 100 times a second | interrupts on the idle board 4000 → 66 a second |
| The other end of a pipe is woken once the pipe's lock is free, and only if it sleeps | 8 pipes with 1 KiB writes, 30 MB each, 1.18 → 0.18 s |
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
left the giant lock. Fixed in `4e67c1e` (122 runs without a failure); `tests/mem/thrmemtest`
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

- `EVFILT_TIMER` timers end on the 1 ms tick. The timeouts of `kevent`, `poll`, `select` and
  `nanosleep` are exact.
- nice 10 gets a larger share than Linux gives it (17 % against 10 %, 2026-12-20), because
  nice plus the burst penalty is clamped at 19.
