# unoq and Linux

Where unoq stands next to the Linux that Arduino ships for the same board, as of **2026-12-26**
(unoq `f67b6af`).

- **Speed: ahead or level everywhere we measured.** 70 measurements on the same board: unoq is
  ahead in 55, level in 15 and behind in 0.
- **Hardware: far behind.** The processor, eMMC, USB device port, Wi-Fi, Bluetooth and GPIO work.
  There is no driver for the GPU, a display, the video codecs, cameras, analogue audio or USB host.
- **Software: far behind.** unoq has OpenBSD's base tools and [`pkg`](pkg.md) for OpenBSD's
  `arm64` packages (57 tried so far). Linux has all of Debian.
- **Trust: far behind.** unoq is weeks old, and its longest run under mixed load with every
  result checked is 42 minutes. Linux has been in daily use for decades.

So unoq is the faster system for work that needs only the processor, memory, card and network of
this one board. For anything else, use Linux.

| | unoq | Linux on the UNO Q |
|---|---|---|
| Kernel | own, BSD-style, 233 k lines, 133 k of them OpenBSD's network and Wi-Fi stack | 7.0.0-g122c2c22d838, Arduino's package |
| Userland | OpenBSD's libc and tools, built from source | Debian 13 |
| Made for | this board, and QEMU | nearly every computer |
| Kernel image | about 3 MB in memory, no modules | 15.8 MB, plus 1708 modules (80 MB) |

**Where this comes from.** Speed is measured on the board. The unoq side of the other tables is read
from its source and from a running board. The Linux side is read from the configuration and module
list of Arduino's kernel package and from Arduino's data sheet (ABX00162). We only used the drivers
the benchmark needs (eMMC, USB device port, watchdog) and did **not** try the others ourselves.

## Speed

![How many times as fast as Linux unoq is, for 19 of the 70 measurements](img/versus-linux.png)

Every number, the method and how to repeat it are in [performance.md](performance.md). In short:

| Area | Result |
|---|---|
| Starting programs, `fork`, pipes, system calls, mapping memory | unoq 1.2 to 6 times as fast |
| Four processes or threads at once in the kernel | unoq 1.6 to 4.5 times as fast |
| Real programs in RAM: git, SQLite, Redis, compilers, shell scripts | unoq up to 2 times as fast, 4 of 23 level; the pause when Redis starts a save is 13 times shorter |
| Real programs on the eMMC | unoq up to 2.5 times as fast, 4 of 16 level |
| A busy machine: 60 Hz frames missed, of 300 | none on unoq, 66 to 70 on Linux |
| Pure computing, memory bandwidth, TCP over USB | level: the hardware is the limit |

What to know before quoting this:

- **Part of the lead is bought.** unoq's `malloc` randomises less than OpenBSD's, and its file system
  had no journal when these were measured, which now makes `fsync` cost more (see
  [Storage](#storage) and [Security](#security)).
- **Linux's settings are Arduino's, not tuned.** The 2 ms sleep is the clearest case: Linux wakes
  59 us late and unoq 2.6 us, but Linux lets ordinary threads sleep up to 50 us longer on purpose, to
  save power. A program can turn that off (`PR_SET_TIMERSLACK`); we did not measure it that way.
- **Both ran at 1.61 GHz;** the processor is rated for 2.0. unoq runs at 2.0 since 2026-12-27, but these
  numbers are from before. Linux's clock driver did not come up in the benchmark boot, so an installed
  Arduino Linux may compute faster than the one measured here.
- **There is a newer Arduino kernel.** The image of 2026-11-09 has 7.2.11. These numbers are
  for 7.0.
- **The measured unoq is `56c9363`,** five commits before the one above. Those fix a lost
  `SIGKILL` and add tests, memory statistics and these docs; the benchmarks were not run again.
- **Not measured on both:** Wi-Fi, power use, boot time, memory use after boot, long uptimes.

## Hardware

| Part of the board | unoq | Linux |
|---|---|---|
| 4 × Cortex-A53 | all four | all four |
| CPU clock | 2.0 GHz, slower when the chip gets hot or by hand (`sysctl hw.setperf`); it does not follow the load | driver is in, but it was not active in our benchmark boot |
| Deep idle, suspend | idle cores take no clock tick; cutting their power works, but is off (`deepidle`), because it made nothing cooler. No suspend | drivers are in |
| Temperature sensors | yes, `sysctl hw.sensors` | yes (`tsens`) |
| eMMC | HS400, command queue | yes |
| USB as a device | console and Ethernet (NCM), at the same time | yes, any gadget |
| USB as a host (keyboard, stick, hub) | **no** | yes |
| USB 3 speed | no | not on our board either ([why](known-issues.md#network)) |
| Wi-Fi | joins a WPA2 network, 2.4 and 5 GHz; no access point, European channels only | yes (`ath10k`) |
| Bluetooth | Low Energy, a terminal, keyboards, sound to a speaker | yes, BlueZ |
| GPU (Adreno 702) | **no** | OpenGL and Vulkan through Mesa |
| Display (USB-C or MIPI) | **no** | yes, up to 1920 × 1080 |
| Video codecs | **no** | H.264 and H.265 both ways, VP9 decoding |
| Cameras (MIPI) | **no** | yes (`camss`) |
| Analogue audio | **no**, sound only over Bluetooth | driver is in (`pm4125`) |
| GPIO | yes, `gpio(4)` | yes |
| I2C and SPI for programs | no | drivers are in |
| The STM32 microcontroller | flashed and called through `duo` | Arduino App Lab and its Bridge |
| Clock, watchdog | yes | yes |

Wi-Fi, Bluetooth and the modem processor need Qualcomm's firmware on both systems.

## Kernel

| | unoq | Linux |
|---|---|---|
| Several CPUs in the kernel at once | yes, no giant lock | yes |
| Kernel code can be interrupted by another thread | with the boot option `preempt`; without it a thread runs until it sleeps or returns | yes (`PREEMPT`) |
| Scheduler | EEVDF with BORE, 1000 Hz | EEVDF, 250 Hz |
| `nice 10` next to `nice 0` | gets 17 % | gets 10 %, as intended |
| Exact timeouts | `nanosleep`, `poll`, `select` and `kevent`; `EVFILT_TIMER` ends on the 1 ms tick | all of them |
| Large pages | 2 MiB, for big anonymous memory | 2 MiB (`THP`, set to `always`) |
| Swap | to a file or partition | the same, plus compressed RAM (`zram`, `zswap`) |
| Waiting for many things | `kqueue`, `poll` | `epoll`, `poll`, `io_uring` |
| Containers | no | namespaces and cgroups |
| Virtual machines | no | KVM is built in, but this board's firmware starts the kernel at EL1, where it cannot run |
| Loadable drivers | no | yes |
| Looking inside | `ktrace`, `ptrace`, a tick profiler (`/dev/kprof`), `vmstat`, `kmemstat`, `waitstat` (time lost waiting for a CPU or a lock) | `perf`, eBPF, `strace`, `gdb` |

### Storage

| | unoq | Linux |
|---|---|---|
| File systems | FFS and tmpfs | ext4, Btrfs, FAT, exFAT, NFS, SquashFS, FUSE and more |
| After a power cut | the metadata journal is replayed ([journal.md](journal.md)); what was `fsync`ed is there | the journal is replayed |
| FAT partition (boot) | only with the `mtools` programs | mounted |
| Software RAID, volumes | no | yes |
| Disk encryption | no | not in Arduino's kernel (`DM_CRYPT` is off) |
| Quotas | no | yes |

unoq's power cuts were tried by killing QEMU while it writes, not on the real card.

### Network

Both have TCP, UDP, IPv4 and IPv6, DHCP, packet capture and SSH. unoq's stack is OpenBSD's.

| | unoq | Linux |
|---|---|---|
| Firewall | `pf` is in the source, but in no image since 2026-12-27 | `nftables` |
| WireGuard | in the source, but in no image since 2026-12-27 | not in Arduino's kernel (`WIREGUARD` is off) |
| Bridges, virtual interfaces | no | yes |

## Programs

unoq speaks OpenBSD's arm64 system call interface: 211 of its 220 calls exist. The missing nine are
`acct`, `profil`, `quotactl`, `sysarch`, `nfssvc` and the four NFS file handle calls.

| | unoq | Linux |
|---|---|---|
| On the board | about 200 programs: OpenBSD's base tools, `ksh`, `vi`, `mg`, `tmux`, `top`, `ssh`, `tcpdump`, and our tests | a full Debian |
| Getting more | [`pkg install`](pkg.md): OpenBSD's packages, about 12 900. Or cross-compile on a PC with `tools/xcc`, Rust with `tools/rust/build.sh` | `apt` |
| Known to work | 57 packages tried (64 checks), among them Python, Node.js, Go, Java, gcc, PostgreSQL, nginx, ffmpeg ([the list](packages.md#what-was-tried)) | everything packaged |
| Not in the image | a compiler, Python, `curl`: one `pkg` command each. Nothing graphical | |
| The other system's programs | static Linux programs with one thread, through 115 translated calls. musl works, Debian's glibc crashes at start | none of unoq's |

## Security

| | unoq | Linux |
|---|---|---|
| A program limits itself | `pledge` and `unveil`, enforced | `seccomp` |
| Memory both writable and executable | refused | allowed |
| Random addresses for programs | **no**: programs, `ld.so` and mappings are where they always are | yes |
| Random address for the kernel | **no** | yes |
| Stack protector | programs yes, **kernel no** | both |
| Heap checks | double and bogus frees caught; some randomness given up for speed | glibc's own |
| System-wide policy | `securelevel` | AppArmor, SELinux |
| Remote login | SSH with keys only | as configured |
| Security updates | base/kernel: none, you build a new image; packages: `pkg upgrade` within the same OpenBSD release | Debian's |
| Outside review | none | constant |

unoq's base programs carry OpenBSD's `pledge` calls, so many of them limit themselves without any
setup. That does not make up for the fixed addresses and for a kernel only its author has looked at.
Don't put unoq on the open internet.

## Reliability

What has been checked on unoq:

- **Mixed load on the board** (`tests/soak`): compilers, git, databases, storage, memory and network
  at once, every result compared. The longest run is 11 rounds in 42 minutes without an error
  (2026-12-24). It ended when the board was unplugged; two longer ones were stopped by hand after
  about 20 minutes.
- **Kernel memory:** 34 kinds of work repeated in QEMU, and what does not come back is a failure
  ([leak-audit.md](leak-audit.md)).
- **Power cuts** in QEMU, again and again while it writes.
- **By itself:** the board restarts after a panic and keeps the log, Wi-Fi comes back after its
  firmware crashes, and a new kernel becomes the default only after it has booted once.

What has not:

- **Days or weeks of uptime.** The board gets its power from a PC's USB port and goes off with
  the PC.
- One reset during an upgrade on 2026-12-23 is unexplained. It did not happen again.

The open problems are in [known-issues.md](known-issues.md). Linux has bugs too, but far more people
have run into them before you do.

## Which one

**unoq,** if the job is a small server, a script, a database or a controller on this board, you can
compile what it needs, and you can live with a restart. Or if you want a kernel you can read.

**Linux,** if you need a screen, a camera, video, the GPU, a USB device plugged into the board,
containers, or anything from `apt` that OpenBSD does not package, or if it has to be right.

## Keeping this page true

Change this page in the same commit as whatever makes it wrong, and set the date and commit at the
top. A driver changes [Hardware](#hardware) and the summary; a system call or a new program,
[Programs](#programs); a long run or a crash, [Reliability](#reliability).

After a new benchmark, put the tables into `performance.md` and run `tools/media/charts.py`. It draws
the chart from them, counts the rows, and fails while this page or the README still give the old
result.
