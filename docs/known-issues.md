# Known issues and rough edges

Working state after the wave-1 merge (2026-11-18): threads, pty/FIFO/SysV
IPC, eMMC DMA and the network stack are merged and pass their tests in
QEMU. This file lists what is left rough, not fixed on purpose. Newest
first within each section.

## Untested on the board
- **ecm0 (USB Ethernet through the real stack).** `sys/net/if_ecm.c` is new
  and has not run on hardware yet; QEMU has no dwc3, so it never attaches
  there. rc gives it 10.0.0.2/24 (host side 10.0.0.1). The boot option
  `netprobe` still selects the old standalone ARP/ping responder instead.
- **eMMC DMA.** Only QEMU's sdhci-pci model was tested (40/40). Run
  `tools/emmc-test.sh` on the board before trusting it for the root fs;
  the driver falls back to PIO if its self-check fails.
- Pty, SysV IPC and threads were only tested in QEMU.

## Network
- ecm0: link state is always reported up; it does not follow `ecm_up`
  (host opening/closing the link). Frames sent while the host has the
  link closed are dropped and counted as output errors.
- ecm0: no multicast filter; every frame from the host is taken.
- ecm0 copies each frame twice on transmit (mbuf -> buffer -> dwc3 queue).
- Rare duplicate frames on the ECM link (~1 in 10k), seen with netprobe;
  cause unknown, recheck with ecm0.
- `ps_rtableid` is not inherited on fork (always 0). Harmless while only
  routing table 0 exists.
- No DHCP client, no sshd yet (net phases 4-5 in `docs/netport.md`).
- Throughput in QEMU: ~52-59 MB/s guest->host, ~39 MB/s host->guest.

## IPC / tty
- FIFOs were tested on /tmp (tmpfs) only in this round, not on FFS.
- tmux starts (`tmux new -d`, `tmux ls`) once the UTF-8 ctype table is
  installed (tools/build-locale.sh, LC_CTYPE set in /etc/profile); not
  tested interactively. Programs started outside a login shell have no
  LC_CTYPE and fall back to ASCII.
- The ipc tests count fewer PASS lines when stdout is a file or pipe
  (121 on a tty, 104 redirected): children that fork or die by a signal
  lose their stdio buffer. No FAIL either way; the tests should fflush
  before fork.
- sysv_test prints `signal 11` on purpose (the SHM_RDONLY write test).

## Kernel
- top(1) shows no CPU-state percentages and no memory line: the kernel
  lacks the `kern.cpustats` and `vm.uvmexp` sysctls, so there is no way
  to read free memory or idle time from userland. sysctl(8) itself is not
  in the image either.
- One giant lock; kqueue, ptrace/ktrace not implemented (wave 2).
- `taskq_destroy` panics (never needed so far).

## Build
- Userland build prints ~8 warnings (libcurses fallback.c pointer-sign,
  missing outline_atomic `.S` files in compiler_rt); harmless so far.

## Board state
- One 190 KB orphaned inode on the board's root FFS from before the
  shutdown reap existed; fsck reports it as UNREF FILE.
