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

![An Arduino UNO Q running unoq, with a duo app on the LED matrix](docs/img/board.jpg)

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
- **Hosts an MCU platform:** [`duo`](https://github.com/zsigisti/duo-gadgets) builds and flashes apps for the board's STM32U585
  from the CPU side, through this kernel's `gpio(4)` extension.

This is a hobby kernel for one board. It is **not** a general-purpose OS (see
[When to use something else](#when-to-use-something-else)).

![Booting in QEMU, then tmux and top](docs/img/boot.gif)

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
| eMMC (ADMA2 DMA, PIO fallback), FFS root and `/home` | yes | yes (HS400, DMA 240 MB/s raw read) |
| pty, FIFO, SysV IPC, fd passing, kqueue, tmux | yes | yes |
| Swap (anonymous pages, `swapctl(2)` in OpenBSD's ABI) | yes | yes |
| TCP/UDP, DHCP, resolvd, tcpdump | yes (`vio0`) | yes, over `ecm0` (USB CDC-NCM) |
| USB NCM to Linux | n/a | yes, 33-40 MiB/s ([performance](docs/performance.md)) |
| USB NCM to Windows 11 | n/a | yes (VM with the board passed through; works, slow) |
| `gpio(4)` and `GPIOPINBATCH` | n/a | yes (drives duo's SWD flasher) |
| WireGuard + pf relay profile | yes, 6/6 checks | not run |
| Bluetooth (WCN3988) | n/a | powers up, answers HCI Reset; no HCI stack |
| SuperSpeed USB | n/a | no: the ANX7625 crossbar never loads its firmware |

## Where unoq beats Linux

Same board, same day, against the Linux that Arduino ships for it (kernel 7.0). This list
has only wins. **Linux still wins elsewhere**: zstd, Lua, larger SQLite jobs, pipelined Redis,
`git grep`, and unpacking files onto the eMMC. Every result, both ways, is in
**[docs/performance.md](docs/performance.md)**.

| Real programs | unoq | Linux | |
|---|---|---|---|
| Redis, pause when a background save starts | 1.1 ms | 11.0 ms | **10×** |
| Delete a source tree on the eMMC, and sync | 50 ms | 145 ms | **2.9×** |
| Unpack a 30 MB tar in RAM (each system's own `tar`) | 82 ms | 170 ms | **2.1×** |
| Shell script that starts 500 programs | 721 ms | 1.11 s | **1.5×** |
| Redis SET / GET / LPUSH, one request at a time | 39 k/s | 25.6 k/s | **1.5×** |
| SQLite in RAM, 1000 inserts, a transaction each | 163 ms | 204 ms | **1.26×** |
| `git status` with nothing cached | 723 ms | 802 ms | **1.11×** |
| Compile Lua three times, one file at a time | 849 ms | 918 ms | **1.08×** |
| `git add` + `commit` of Redis, in RAM | 1.62 s | 1.73 s | **1.06×** |

| Kernel | unoq | Linux | |
|---|---|---|---|
| Wake up from a 2 ms sleep, late by | 2.6 us | 60 us | **23×** |
| Start a program (fork + exec + wait) | 310 us | 1.35 ms | **4.3×** |
| 4 processes touching new memory | 9288/s | 2720/s | **3.4×** |
| Fork a process with 256 MiB in use | 0.20 ms | 0.65 ms | **3.2×** |
| Pipe round trip | 6.9 us | 17.0 us | **2.5×** |
| 60 Hz UI frames missed on a fully loaded machine | 0 of 300 | 69-102 of 300 | |
| Page fault on a cached file | 0.42 us | 0.80 us | **1.9×** |
| Raw eMMC read in 64 KiB requests | 246 MB/s | 136 MB/s | **1.8×** |
| System call | 221 ns | 332 ns | **1.5×** |
| Random 4 KiB eMMC read | 178 us | 214 us | **1.2×** |
| TCP over USB, host to board | 33.6 MiB/s | 29.3 MiB/s | **1.15×** |

Compared with Arduino's Linux on the same board (2026-12-20):

![unoq speed divided by Linux speed, 13 measurements](docs/img/versus-linux.png)

## When to use something else

- **A server you can log into.** There is no sshd yet; you manage the board over the USB
  console. If you want a small ARM Linux or OpenBSD box, use those.
- **The most speed from one long computation.** OpenBSD's hardened `malloc` costs programs that
  allocate a lot: Lua is about 1.3× slower than on Linux.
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
| `tests/regress/run.sh` | memory, file system and IPC tests, three QEMU machines at once |
| `tools/realapps/` | real programs, timed on unoq and on Linux, outputs checked |
| `tests/net/qemu-net-test.sh` | ping, UDP and TCP both ways, 100 MiB checked by sha256 |
| `tests/net/ncm-bench.sh` | board USB throughput, sha256 checked |
| `tests/relay/qemu-relay-test.sh` | WireGuard handshake, pf NAT, hashed upload (6/6) |
| `tests/leak/qemu-leak.sh` | kernel memory leaks: 34 workloads in loops, growth per malloc site and pool |
| `tests/emmc/qemu-emmc.sh` | SDHCI: DMA vs PIO, ADMA2, DMA error falls back to PIO |
| `tests/swap`, `tests/kq`, `tests/thr`, `tests/ipc`, `tests/linux`, ... | the area they are named after |

`tests/net/qemu-dhcp-test.sh` once passed 13 of 18 checks in a run on 2026-11-19, probably a
timing race; rerun before trusting a failure.

The images are made by `tools/media/terminal.py` (QEMU recordings) and `tools/media/charts.py`.

## Documentation

| | |
|---|---|
| [performance.md](docs/performance.md) | every measurement, how to repeat it, the comparison with Linux |
| [known-issues.md](docs/known-issues.md) | what does not work, kept current |
| [profiles.md](docs/profiles.md) | the base, relay and infer images |
| [netport.md](docs/netport.md) | how OpenBSD's network stack was ported |
| [giant-lock.md](docs/giant-lock.md), [nogiant.md](docs/nogiant.md) | locking, and taking the giant lock out |
| [leak-audit.md](docs/leak-audit.md), [review-2026-12-20.md](docs/review-2026-12-20.md) | audits of the kernel |

## Credits and sources

- **AI:** Anthropic's Claude (through Claude Code) and Devin wrote the code, with a human directing.
- **[OpenBSD](https://github.com/openbsd/src)**, commit `01f949d` (2026-11-15): the userland in `contrib/openbsd`,
  the network stack, pf, WireGuard and other files in `sys/` that carry OpenBSD's headers.
- **GNU mtools 4.0.48** in `contrib/`; **Arm Optimized Routines** for the libc string functions.
- **Schedulers:** EEVDF (Stoica and Abdel-Wahab) and BORE's burst penalty, written from the papers.
- **Hardware protocols:** JEDEC eMMC 5.1, the Linux kernel's `sdhci-msm` and `anx7625` drivers as references,
  and the Arduino UNO Q schematic and datasheet.

This public repository is a filtered copy of the development one: proprietary vendor
firmware, build caches and private addresses were removed from its whole history. Dates are the real ones,
but commit ids differ, so ids quoted in the documents may not resolve here.

## License

MIT for unoq's own code, see [LICENSE](LICENSE). Third-party code keeps its own license:
`contrib/` (OpenBSD's per-file BSD-style licenses, GNU mtools under GPL), files imported
from OpenBSD that carry their own header. The ANX7625 vendor firmware
(`sys/dev/qcom/anx7625_ocm_mi2.c`) is not covered and not published; the kernel builds without it.
