<h1 align="center">unoq</h1>

<p align="center">
  A BSD-style arm64 kernel for the Arduino UNO Q. OpenBSD's libc and base programs run on it.
</p>

<p align="center">
  <img alt="Board" src="https://img.shields.io/badge/board-Arduino%20UNO%20Q%20(QRB2210)-informational">
  <img alt="Arch" src="https://img.shields.io/badge/arch-arm64%20%C3%97%204-informational">
  <img alt="Status" src="https://img.shields.io/badge/status-work%20in%20progress-yellow">
  <img alt="License: MIT" src="https://img.shields.io/badge/license-MIT-blue">
  <img alt="AI-generated" src="https://img.shields.io/badge/AI--generated-Claude%20%2B%20Devin-orange">
</p>

> [!WARNING]
> **This project is AI-generated.** Claude and Devin wrote the code and these docs, and no human
> expert has checked them. Expect bugs, and don't trust it with anything important.

![An Arduino UNO Q running unoq, with a duo app on the LED matrix](docs/img/board.jpg)

Install it on a board, or update one, from a Linux PC with the board plugged in
([what it does](docs/install.md)):

```sh
curl -fsSL https://raw.githubusercontent.com/zsigisti/unoq/main/install.sh | bash
```

Or build it yourself:

```sh
tools/build-userland.sh        # OpenBSD libs and programs, packed into a ramdisk
make                           # kernel + EFI loader, ramdisk embedded
tools/qemu-run.sh 40 input.txt # boot it in QEMU and type input.txt into the shell
```

- **OpenBSD ABI:** the kernel speaks OpenBSD's arm64 syscall interface, so libc, ksh, tmux,
  tcpdump and dhcpleased are built from OpenBSD's sources ([details](#design)). The few
  changes, a faster `malloc` above all, are in `patches/openbsd/`.
- **Runs on the real board:** boots from the eMMC with an FFS root, on all 4 Cortex-A53 cores,
  with USB console and Ethernet-over-USB ([numbers and caveats](#results)).
- **Networking:** OpenBSD's TCP/IP stack. Its firewall (pf) and WireGuard are in the source, but
  no image switches them on.
- **Testable without hardware:** almost everything boots in QEMU, and the tests check
  themselves (`PASS` / `FAIL` lines, sha256 on every transfer).
- **Hosts an MCU platform:** `duo` builds and flashes apps for the board's STM32U585
  from the CPU side, through this kernel's `gpio(4)` extension.

This is a hobby kernel for one board. It is **not** a general-purpose OS (see
[When to use something else](#when-to-use-something-else)).

Booting in QEMU, then tmux and top:

![Booting in QEMU, then tmux and top](docs/img/boot.gif)

## Using it

You need a Linux host with clang/lld, `qemu-system-aarch64`, `python3` and OpenBSD's build
tools (the userland script builds `yacc` itself; bison breaks libpcap).

```sh
tools/build-userland.sh [profile]   # always before make, after touching contrib/ or userland/
make [PROFILE=<profile>]            # obj/<profile>/kernel.elf, efiboot.efi, ESP tree
make profiles                       # list profiles: base, infer
make qemu                           # interactive boot
```

Run the kernel's own facility tests by putting `selftest` in `obj/<profile>/esp/cmdline.txt`;
it prints `selftest: N passed, M failed` and must keep reporting 0 failed.

**On the board.** `tools/arduq` opens a shell, runs commands and copies files over USB ssh,
network ssh or the USB console; `tools/board.sh` installs upgrades and tries kernels
(`tools/con.py` is the raw console helper).
The board boots the kernel through systemd-boot from the eMMC. Kernel upgrades go to the EFI
partition, and a kernel only becomes the default after it has booted once
(`good.efi`). Boot options (`msgbuf=`, `qcuart`, `qcrpm`, `usbss`, ...) are listed in the
[documentation](#documentation).

**Installing programs.** `pkg install git python%3` on the board: OpenBSD's own arm64 packages run
unchanged, and `pkg setup comp` brings a C and C++ compiler ([pkg.md](docs/pkg.md),
[packages.md](docs/packages.md)).

**Writing programs.** Build C programs with `tools/xcc`, a cross-compiler wrapper against the
sysroot. A program written for OpenBSD arm64 runs as it is. Static Linux aarch64 binaries
also start, through a small syscall translation layer (115 calls, one thread).

## Results

Measured on the board unless it says QEMU.

| Area | QEMU | Board |
|---|---|---|
| Boot, SMP (4 CPUs), threads | yes | yes |
| eMMC (ADMA2 DMA, PIO fallback), FFS with a metadata journal | yes | yes (HS400, DMA 240 MB/s raw read) |
| pty, FIFO, SysV IPC, fd passing, kqueue, tmux | yes | yes |
| Swap (anonymous pages, `swapctl(2)` in OpenBSD's ABI) | yes | yes |
| TCP/UDP, DHCP, resolvd, tcpdump | yes (`vio0`) | yes, over `ecm0` (USB CDC-NCM) |
| USB NCM to Linux | n/a | yes, 43 MiB/s up, 36 down ([performance](docs/performance.md)) |
| USB NCM to Windows 11 | n/a | yes (VM with the board passed through; works, slow) |
| `gpio(4)` and `GPIOPINBATCH` | n/a | yes (drives duo's SWD flasher) |
| Bluetooth LE (WCN3988): pairing, terminal over the air, keyboards and mice | n/a | yes, tested against a Linux laptop |
| Sound: `/dev/audio0`, `play`, `volume`, mixed, to a Bluetooth speaker | mixer only | yes (Sony SRS-XB12); `/dev/audio0` not yet listened to on one |
| Wi-Fi (WCN3990): WPA2, 2.4 and 5 GHz, station only | n/a | yes, about 20 MB/s, comes back by itself after a firmware crash; runs Qualcomm's own firmware, which is included |
| sshd (keys only), ntpd | builds | yes |
| SuperSpeed USB | n/a | no: the ANX7625 chip on this board is faulty ([known-issues.md](docs/known-issues.md#network)) |

## unoq and Linux

Same board, same day, the same freshly trimmed eMMC, against the Linux that Arduino ships for
it (kernel 7.0). In 31 kernel measurements and 39 of real programs, unoq is ahead in 55 of 70 and
behind in none. **Level** are the other 15: the CPU score, memory bandwidth, zstd -3, Lua, tcc on
one big file and `git status`, where the kernel has little to do, TCP over USB, and `git clone`
and `gc` on the eMMC. These are the clear wins; every result is in [performance.md](docs/performance.md).

That is speed. In drivers, programs and proven reliability Linux is far ahead: unoq has no GPU,
display, camera, video or USB host support, for a start. **[docs/linux.md](docs/linux.md)** has the
whole comparison, part by part.

| Real programs | unoq | Linux | |
|---|---|---|---|
| Redis, pause when a background save starts | 0.9 ms | 10.9 ms | **13×** |
| Delete a source tree on the eMMC, and sync | 55 ms | 137 ms | **2.5×** |
| Redis SET / GET / LPUSH, one request at a time | 52 k/s | 25.4 k/s | **2.0×** |
| Unpack a 30 MB tar on the eMMC (each system's own `tar`) | 111 ms | 223 ms | **2.0×** |
| 1000 SQLite inserts on the eMMC, a transaction each | 3.16 s | 5.39 s | **1.7×** |
| Shell script that starts 500 programs | 680 ms | 1.11 s | **1.6×** |
| `git add` + `commit` of Redis on the eMMC | 1.32 s | 1.81 s | **1.37×** |
| Compile Lua three times, one file at a time | 756 ms | 914 ms | **1.21×** |
| SQLite's own speed test on the eMMC | 7.09 s | 7.91 s | **1.12×** |
| Decompress 30 MB with zstd | 250 ms | 271 ms | **1.08×** |

| Kernel | unoq | Linux | |
|---|---|---|---|
| Wake up from a 2 ms sleep, late by (Linux adds up to 50 us on purpose, [why](docs/linux.md#speed)) | 2.6 us | 59 us | **23×** |
| Start a program (fork + exec + wait) | 273 us | 1.36 ms | **5.0×** |
| Fork a process with 256 MiB in use | 0.17 ms | 0.64 ms | **3.7×** |
| 4 processes touching new memory | 9562/s | 2744/s | **3.5×** |
| Pipe round trip | 5.1 us | 16.9 us | **3.3×** |
| 60 Hz UI frames missed on a fully loaded machine | 0 of 300 | 66-70 of 300 | |
| Page fault on a cached file | 0.52 us | 0.79 us | **1.5×** |
| System call | 224 ns | 333 ns | **1.5×** |
| Raw eMMC read in 64 KiB requests | 188 MB/s | 128 MB/s | **1.5×** |
| Random 4 KiB eMMC read, blocks with data | 178 us | 211 us | **1.2×** |

## When to use something else

- **Anything but this board.** There are drivers for the UNO Q and for QEMU, nothing else.
- **Data you can't lose.** The file system journals its metadata ([docs/journal.md](docs/journal.md)),
  but the whole thing is weeks old and power cuts were only tried in QEMU, where what was
  `fsync`ed has survived every one.
- **Fast USB.** It tops out at USB 2.0 until the ANX7625 problem is solved.

## Design

```
sys/            kernel (about 233k lines, more than half of it OpenBSD's network and Wi-Fi stack)
  arch/arm64    boot, MMU, exceptions, syscall entry
  kern, uvm     processes, VFS, VM with swap, linuxulator (sys_linux.c)
  dev/          qcom (clocks, regulators, GENI UART/I2C, eMMC), usb (dwc3), virtio
  net, netinet  OpenBSD's stack on unoq's shims in sys/netcompat
stand/efiboot   the EFI loader that embeds the kernel
contrib/        third-party sources, untouched (OpenBSD base, mtools); our changes are in patches/
userland/       unoq's own programs (init, pkg, btd, btctl, modemd, emmcctl, fstrim, kmemstat, waitstat, play, hassh64)
profiles/       what goes into an image: base, infer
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
| `tests/regress/run.sh` | memory, swap, file system and IPC tests, four QEMU machines at once |
| `tests/leak/lanes.sh` | 34 kinds of kernel work, repeated: memory that does not come back |
| `tests/soak/soak.sh` | hours of mixed load on the board, every result checked |
| `tests/fs/powercut.sh` | the machine killed while it writes, again and again: it must come back by itself, nothing lost |
| `tools/realapps/` | real programs, timed on unoq and on Linux, outputs checked |
| `tests/install/qemu-install.sh` | the installer on a machine that plays a board with Arduino's Linux: backup, interrupted install, update |
| `tests/pkg/pkgtest.sh` | 57 OpenBSD packages on the board, 64 checks |
| `tests/net/qemu-net-test.sh` | ping, UDP and TCP both ways, 100 MiB checked by sha256 |
| `tests/net/ncm-bench.sh` | board USB throughput, sha256 checked |
| `tests/leak/qemu-leak.sh` | kernel memory leaks: 34 workloads in loops, growth per malloc site and pool |
| `tests/emmc/qemu-emmc.sh` | SDHCI: DMA vs PIO, ADMA2, DMA error falls back to PIO |
| `tests/swap`, `tests/kq`, `tests/thr`, `tests/ipc`, `tests/linux`, ... | the area they are named after |

`tests/net/qemu-dhcp-test.sh` once passed 13 of 18 checks in a run on 2026-11-19, probably a
timing race; rerun before trusting a failure.

The images are made by `tools/media/terminal.py` (QEMU recordings) and `tools/media/charts.py`.

## Documentation

| | |
|---|---|
| [install.md](docs/install.md) | the installer: what it does, backups, going back to Arduino's Linux |
| [linux.md](docs/linux.md) | unoq next to Linux: speed, hardware, features, security, reliability |
| [pkg.md](docs/pkg.md) | using `pkg`: commands, setup, mirrors, `rcctl` and troubleshooting |
| [packages.md](docs/packages.md) | packages tried on the board and what the kernel needed |
| [performance.md](docs/performance.md) | every measurement and how to repeat it |
| [known-issues.md](docs/known-issues.md) | what does not work, kept current |
| [profiles.md](docs/profiles.md) | the base and infer images |
| [netport.md](docs/netport.md) | how OpenBSD's network stack was ported |
| [giant-lock.md](docs/giant-lock.md), [nogiant.md](docs/nogiant.md) | locking, and taking the giant lock out |
| [review-2026-12-27.md](docs/review-2026-12-27.md) | three outside reviews, checked, and the plan that came out of them |
| [leak-audit.md](docs/leak-audit.md), [review-2026-12-20.md](docs/review-2026-12-20.md) | audits of the kernel |

## License

MIT for unoq's own code, see [LICENSE](LICENSE). Third-party code keeps its own license:
`contrib/` (OpenBSD's per-file BSD-style licenses, GNU mtools under GPL), files imported
from OpenBSD that carry their own header. The Wi-Fi and Bluetooth firmware (`contrib/firmware`) is
Qualcomm's, binary only, and may be passed on unchanged with its
[license](contrib/firmware/LICENSE.qcom). The ANX7625 firmware
(`sys/dev/qcom/anx7625_ocm_mi2.c`) is Analogix's and not under the MIT license; the kernel also builds
without it.
