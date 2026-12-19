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

## Current numbers (`crux unoq`, 2026-12-19, after the fork change)

```
[CPU]  ST score 131  MT score 428  speedup 3.27x  (4 threads)
       LZ4 ST 906 MB/s  SHA-256 ST 101.5 MB/s  sort ST 11.43 M/s
[MEM]  STREAM copy 4.82  scale 4.76  add 3.32  triad 3.13 GB/s
[OS]   syscall (getppid)        276 ns
       pipe round trip          p50    5.7 us  p99    7.1 us  max   11.1 us  (n=5000)
       fork + wait              p50    711 us  p99    724 us  max    806 us  (n=300)
       fork + exec + wait       p50    872 us  p99    906 us  max   3693 us  (n=150)
       page fault (anon)        1675 ns
       mmap + munmap 64 KiB     3.3 us
       file create/4K/unlink    p50   38.2 us  p99   46.4 us  max   2817 us  (n=500)
[SCHED] 8 hogs; hz 1000, BORE on
       wake late (2 ms), idle   p50    1.2 us  p99   1002 us  max   1003 us  (n=500)
       wake late (2 ms), load   p50   1002 us  p99   1003 us  max   1004 us  (n=500)
       pipe round trip, load    p50    8.1 us  p99   10.0 us  max   12.9 us  (n=500)
       UI frame 6 ms / 16 ms    p50   6464 us  p99   6988 us  max   7004 us  (n=300)  missed 0
       fairness min/max         0.997
       nice 10 vs 0 share       17%
[I/O]  raw device               /dev/rsd0c
       raw seq read             43.4 MB/s     (239.6 since HS400, see eMMC)
       raw seq read, hogs       43.3 MB/s     (210.4)
       raw random 4K read       p50    263 us  p99    331 us  max   2406 us  (n=1000)
       file write + fsync       13.6 MB/s  (/)
       TCP to 10.0.0.1:5201     board->peer 38.6 MiB/s  peer->board 33.4 MiB/s
```

crux's fork and fork+exec are slower than a small C program's because crux itself is a large
process (fork costs per resident page, see below). File write + `fsync` varies between 13 and
19 MB/s from run to run: that is the eMMC's own write speed.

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
| sequential, `crux unoq` | 43.5 MB/s | 239.6 MB/s |
| sequential, 8 CPU hogs | 43.3 MB/s | 210.4 MB/s |
| sequential, `dd bs=1m` 512 MiB | 43.6 MB/s | 188 MB/s |
| random 4K p50 / p99 | 263 / 331 us | 178 / 215 us |
| file write + `fsync` | 13.6-19.3 MB/s | 24.6 MB/s |

Checks done: the first 470 MiB of the disk hash the same read at HS400 and at the firmware's
HS (sha256). On top of that, at HS400:
- the 64-write DMA self-check passes
- swaptest writes 1.8 GiB of pages to swap and reads them back intact
- `fsck -n` of `/home` is clean

Boot options: `emmc=hs200` or `emmc=ddr52` caps the mode, and `emmc=keep` leaves the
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

`crux unoq --peer` agrees: board to host 40.0 MiB/s, host to board 32.9 MiB/s. The NCM
endpoints use 16-TRB rings (from 24/12 MiB/s with single TRBs). SuperSpeed is blocked by the
board's ANX7625 (no OCM firmware), see `known-issues.md`.

## Known slow paths

What `crux unoq` shows is slow, worst first.

1. **Page fault.** 1.0-1.7 us per anonymous page (exception, map lookup, table walks,
   zeroing); about what Linux takes on an A53.
2. **eMMC writes.** 24.6 MB/s write + `fsync` at HS400 is the card's programming speed, not
   the bus; random 4K reads (178 us at queue depth 1) are the card's own latency too. Command
   queueing (CQE, which the device tree allows) would overlap requests.

Isolating one path: this C program (built with `tools/xcc`) is how the fork cost was pinned
down (79 ms before the fork change, 13.9 ms after):

```c
size_t l = 384 << 20;
char *p = mmap(0, l, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
memset(p, 1, l);
/* time fork() + child _exit(0) + waitpid() */
```
