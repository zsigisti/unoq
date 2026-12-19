<h1 align="center">unoq</h1>

<p align="center">
  A BSD-style arm64 kernel for the Arduino UNO Q. OpenBSD's libc and base programs run on it unmodified.
</p>

<p align="center">
  <img alt="Board" src="https://img.shields.io/badge/board-Arduino%20UNO%20Q%20(QRB2210)-informational">
  <img alt="Arch" src="https://img.shields.io/badge/arch-arm64%20%C3%97%204-informational">
  <img alt="Status" src="https://img.shields.io/badge/status-work%20in%20progress-yellow">
  <img alt="License: MIT" src="https://img.shields.io/badge/license-MIT-blue">
  <img alt="AI-generated" src="https://img.shields.io/badge/AI--generated-Claude%20%2B%20Devin-orange">
</p>

> [!IMPORTANT]
> **AI-generated.** The kernel, the drivers, the build system, the tests, the documentation and
> this README were written by AI agents (Anthropic's Claude via Claude Code, and Devin), with a
> human directing them. Every number here was measured on the board or in QEMU, but nothing has
> been reviewed by an independent human expert. Treat it accordingly.

```sh
tools/build-userland.sh        # OpenBSD libs and programs, packed into a ramdisk
make                           # kernel + EFI loader, ramdisk embedded
tools/qemu-run.sh 40 input.txt # boot it in QEMU and type input.txt into the shell
```

- **OpenBSD ABI:** the kernel speaks OpenBSD's arm64 syscall interface, so libc, ksh, tmux,
  tcpdump, dhcpleased and pfctl are built from OpenBSD's sources and run unchanged
  ([details](#design)).
- **Runs on the real board:** boots from the eMMC with an FFS root, on all 4 Cortex-A53 cores,
  with USB console and Ethernet-over-USB ([numbers and caveats](#results)).
- **Networking:** OpenBSD's TCP/IP stack, with optional pf and WireGuard.
- **Testable without hardware:** almost everything boots in QEMU, and the tests check
  themselves (`PASS` / `FAIL` lines, sha256 on every transfer).
- **Hosts an MCU platform:** [`duo`](../duo) builds and flashes apps for the board's STM32U585
  from the CPU side, through this kernel's `gpio(4)` extension.

This is a hobby kernel for one board. It is **not** a general-purpose OS (see
[When to use something else](#when-to-use-something-else)).

## Using it

You need a Linux host with clang/lld, `qemu-system-aarch64`, `python3` and OpenBSD's build
tools (the userland script builds `yacc` itself; bison breaks libpcap).

```sh
tools/build-userland.sh [profile]   # always before make, after touching contrib/ or userland/
make [PROFILE=<profile>]            # obj/<profile>/kernel.elf, efiboot.efi, ESP tree
make profiles                       # list profiles: base, relay, infer
make qemu                           # interactive boot
```

Run the kernel's own facility tests by putting `selftest` in `obj/<profile>/esp/cmdline.txt`;
it prints `selftest: N passed, M failed` and must keep reporting 0 failed.

**On the board.** `tools/board.sh` and `tools/con.py` drive the UNO Q over its USB console;
the board boots the kernel through systemd-boot from the eMMC. Kernel upgrades go to the EFI
partition, and a kernel only becomes the default after it has booted once
(`good.efi`). Boot options (`msgbuf=`, `qcuart`, `qcrpm`, `usbss`, ...) are listed in the
[documentation](#documentation).

**Writing programs.** Build C programs with `tools/xcc`, a cross-compiler wrapper against the
sysroot. A program written for OpenBSD arm64 runs as it is. Static Linux aarch64 binaries
also start, through a small syscall translation layer (about 106 calls).

## Results

Measured on the board unless it says QEMU.

| Area | QEMU | Board |
|---|---|---|
| Boot, SMP (4 CPUs), threads | yes | yes |
| eMMC (ADMA2 DMA, PIO fallback), FFS root and `/home` | yes | yes (DMA 40 MB/s, PIO 6.4 MB/s raw read) |
| pty, FIFO, SysV IPC, fd passing, kqueue, tmux | yes | yes |
| Swap (anonymous pages, `swapctl(2)` in OpenBSD's ABI) | yes | yes |
| TCP/UDP, DHCP, resolvd, tcpdump | yes (`vio0`) | yes, over `ecm0` (USB CDC-NCM) |
| USB NCM to Linux | n/a | see below |
| USB NCM to Windows 11 | n/a | yes (VM with the board passed through; works, slow) |
| `gpio(4)` and `GPIOPINBATCH` | n/a | yes (drives duo's SWD flasher) |
| WireGuard + pf relay profile | yes, 6/6 checks | not run |
| Bluetooth (WCN3988) | n/a | powers up, answers HCI Reset; no HCI stack |
| SuperSpeed USB | n/a | no: the ANX7625 crossbar never loads its firmware |

**USB networking** (Linux `cdc_ncm` host, `nc` over TCP, 100 MiB random data each way,
sha256 checked on both ends; USB 2.0 high speed carries about 45-53 MiB/s of payload):

| Direction | Throughput |
|---|---|
| host to board | 32-34 MiB/s |
| board to host | 37-40 MiB/s |

Reproduce it with `tests/net/ncm-bench.sh [MiB]` (a 10.0.0.1/24 address on the host
interface is enough).

**CPU and memory** (crux, a native `aarch64-unknown-openbsd` Rust build, 3 s x3 on the
board). libc's mem/str functions are Arm Optimized Routines, and the kernel's
copyin/copyout copy 32 bytes per loop:

| Benchmark | OpenBSD generic libc | Arm Optimized Routines |
|---|---|---|
| LZ4, single thread | 310 MB/s | 912 MB/s |
| Score, single thread | 101 | 126 |
| Score, 4 threads | 352 | 415 |

For scale: a laptop i5-1245U scores 1055 single-threaded and 3793 multi-threaded.

**Scheduling** (`tests/sched/schedtest` on the board, 8 CPU hogs running on the 4 cores). The
scheduler is EEVDF with BORE's burst penalty, written from the papers, on a 1000 Hz tick:

| Measurement | 4.4BSD priorities, 100 Hz | EEVDF, 1000 Hz | EEVDF + BORE, 1000 Hz |
|---|---|---|---|
| 2 ms sleeper, lateness median / p99 | 8.0 / 8.0 ms | 1.0 / 1.0 ms | 1.0 / 1.0 ms |
| Pipe round trip, median / p99 | 5 / 6 us | 7 / 429 us | 7 / 9 us |
| UI-like frame (6 ms of work every 16 ms), median / p99 | not measured | 13.5 / 16.7 ms, 3 of 200 missed | 6.5 / 7.0 ms, none missed |
| CPU share, nice 10 vs nice 0 | 34% | 16% | 16% |
| Fairness among equal hogs, min/max | 0.98 | 0.995 | 0.999 |

The 1000 Hz tick costs under 1% of CPU throughput (crux LZ4 913 -> 906 MB/s). BORE is what
keeps short-running work (a UI, a shell) as fast as on an idle machine; turn it off with the
`nobore` boot option or `schedtest -B 0`.

## When to use something else

- **A server you can log into.** There is no sshd yet; you manage the board over the USB
  console. If you want a small ARM Linux or OpenBSD box, use those.
- **Anything multi-core heavy.** One giant lock serialises the kernel. SMP works, but it does
  not scale.
- **Sandboxing.** `pledge` and `unveil` are stubs, and all 127 GPIO pins (including the eMMC
  and UART pins) are open to root with no per-pin protection.
- **Fast USB.** It tops out at USB 2.0 until the ANX7625 problem is solved.

## Design

```
sys/            kernel (about 154k lines, most of it the imported OpenBSD network stack)
  arch/arm64    boot, MMU, exceptions, syscall entry
  kern, uvm     processes, VFS, VM with swap, linuxulator (sys_linux.c)
  dev/          qcom (clocks, regulators, GENI UART/I2C, eMMC), usb (dwc3), virtio
  net, netinet  OpenBSD's stack on unoq's shims in sys/netcompat
stand/efiboot   the EFI loader that embeds the kernel
contrib/        third-party sources built unmodified (OpenBSD base, mtools)
userland/       unoq's own programs (init, emmcctl, hassh64)
profiles/       what goes into an image: base, relay (WireGuard + pf), infer
tools/          build, QEMU, board and console scripts
tests/          one directory per area, run under QEMU unless it says board
```

The kernel is C, written to be read next to OpenBSD's sources: a syscall is one
`sys_<name>(SYSARGS)` function, found by `tools/mksyscalls.py` and matched against OpenBSD's
syscall numbers, with no table to edit. The userland is not ported but **built**: OpenBSD's own
Makefiles run through a small bmake shim, against a sysroot generated from the vendored headers.

## Testing

| Test | Checks |
|---|---|
| `selftest` boot option | kernel locks, timeouts, tasks, pools |
| `tests/net/qemu-net-test.sh` | ping, UDP and TCP both ways, 100 MiB checked by sha256 |
| `tests/net/ncm-bench.sh` | board USB throughput, sha256 checked |
| `tests/relay/qemu-relay-test.sh` | WireGuard handshake, pf NAT, hashed upload (6/6) |
| `tests/leak/qemu-leak.sh` | kernel memory leaks: 34 workloads in loops, growth per malloc site and pool |
| `tests/emmc/qemu-emmc.sh` | SDHCI: DMA vs PIO, ADMA2, DMA error falls back to PIO |
| `tests/swap`, `tests/kq`, `tests/thr`, `tests/ipc`, `tests/linux`, ... | the area they are named after |

`tests/net/qemu-dhcp-test.sh` once passed 13 of 18 checks in a run on 2026-11-19, probably a
timing race; rerun before trusting a failure.

## Documentation

Structured pages (architecture, boot, memory, processes, drivers, USB, network, debugging,
known issues) are in the project's docs site under `docs/unoq/`; `docs/known-issues.md` in
this repo is kept current. Board-specific traps are in the "board" page there.

## License

MIT for unoq's own code, see [LICENSE](LICENSE). Third-party code keeps its own license:
`contrib/` (OpenBSD's per-file BSD-style licenses, GNU mtools under GPL), files imported
from OpenBSD that carry their own header, and the ANX7625 vendor firmware in
`sys/dev/qcom/anx7625_ocm_mi2.c`, which is not covered.
