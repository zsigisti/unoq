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

## Current numbers (`crux unoq`, 2026-12-19)

```
[CPU]  ST score 131  MT score 430  speedup 3.28x  (4 threads)
       LZ4 ST 903 MB/s  SHA-256 ST 101.6 MB/s  sort ST 11.42 M/s
[MEM]  STREAM copy 4.79  scale 4.71  add 3.28  triad 3.08 GB/s
[OS]   syscall (getppid)        276 ns
       pipe round trip          p50    5.9 us  p99    7.2 us  max   10.5 us  (n=5000)
       fork + wait              p50   5187 us  p99   5214 us  max   5544 us  (n=300)
       fork + exec + wait       p50   5631 us  p99   5676 us  max   10.5 ms  (n=150)
       page fault (anon)        1663 ns
       mmap + munmap 64 KiB     4.1 us
       file create/4K/unlink    p50   55.3 us  p99   63.6 us  max    249 us  (n=500)
[SCHED] 8 hogs; hz 1000, BORE on
       wake late (2 ms), idle   p50    1.1 us  p99   1002 us  max   1002 us  (n=500)
       wake late (2 ms), load   p50   1002 us  p99   1002 us  max   1004 us  (n=500)
       pipe round trip, load    p50    7.5 us  p99    8.6 us  max    8.9 us  (n=500)
       UI frame 6 ms / 16 ms    p50   6471 us  p99   6992 us  max   7001 us  (n=300)  missed 0
       fairness min/max         0.989
       nice 10 vs 0 share       17%
[I/O]  raw device               /dev/rsd0c
       raw seq read             43.5 MB/s
       raw seq read, hogs       43.4 MB/s
       raw random 4K read       p50    262 us  p99    332 us  max   2493 us  (n=1000)
       file write + fsync       19.3 MB/s  (/)
       TCP to 10.0.0.1:5201     board->peer 40.0 MiB/s  peer->board 32.9 MiB/s
```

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

## eMMC

- ADMA2 DMA: 43.5 MB/s sequential raw read (`dd` or `crux unoq`), the same with 8 CPU hogs
  running; PIO fallback 6.4 MB/s. Random 4K reads: 262 us median, 332 us p99.
- Long waits sleep on the controller interrupt with the giant lock dropped (`sys/dev/sdmmc/sdhc.c`),
  so a disk transfer no longer holds a CPU or the kernel.
- File write + `fsync` on the FFS root: 19.3 MB/s.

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

What `crux unoq` shows is slow, worst first, and the plan for each.

1. **fork.** 144 us for a small process, but about 0.8 us per resident page: 5.2 ms for crux,
   79 ms with 384 MiB touched. `uvmspace_fork()` handles each page with two `pmap_enter()`
   calls, each a table walk and a broadcast TLB invalidate with barriers, and the child's exit
   frees page by page with another invalidate each. Linux does the same walk, but rewrites
   the PTEs in place a table at a time and flushes once.
2. **Page fault.** 1.66 us per anonymous page; most of it is zeroing the page with a generic
   memset and the table walks.
3. **Raw random 4K reads.** 262 us median; not yet compared with the eMMC's own command latency.

Isolating one path: this C program (built with `tools/xcc`) is how the fork cost was pinned
down:

```c
size_t l = 384 << 20;
char *p = mmap(0, l, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
memset(p, 1, l);
/* time fork() + child _exit(0) + waitpid(): 79 ms here, 143 us without p */
```
