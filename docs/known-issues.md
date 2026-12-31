# Known issues and rough edges

Working state after the wave-1 merge (2026-11-18): threads, pty/FIFO/SysV
IPC, eMMC DMA and the network stack are merged and pass their tests in
QEMU. This file lists what is left rough, not fixed on purpose. Newest
first within each section.

## Board (2026-11-18, kernel promoted to known-good)
- Fixed: boot hang/crash on the board. msgbuf_persist() put a 16 KiB copy
  on the 16 KiB boot stack and overflowed into the end of .data (it hit
  tcp_timer_mtx once the net stack grew .data). Copy is static now, boot
  stack 64 KiB. QEMU never runs msgbuf_persist (no msgbuf= option).
- Fixed: ecm0 restarted its send queue from dwc3's interrupt with dwc3's
  lock held (self-deadlock); now deferred to a task.
- Verified on the board: ecm0 ping (2000 fast pings, 0 lost), 50 MB TCP
  each way with matching sha256 (host->board ~19 MB/s); pty/SysV/FIFO
  (FIFO also on FFS /home), thrtest on 4 CPUs, fdpass, tmux.
- eMMC board test passes: DMA 40 MB/s vs PIO 6.4 MB/s raw read; DMA
  reads equal PIO reads (root + ESP), DMA writes read back by DMA and
  PIO, injected error falls back to PIO with correct data. The earlier
  `1 failed` was the test capturing the kernel's "sdhc0: injecting" line
  from the shared console; tools/emmc-test.sh now filters sdhc0 lines.
- Diagnostics added: stall report (a CPU stuck in the kernel for 5 s, or
  without clock ticks; reset after 15 s with panic=reboot; it replaced the
  giant-lock hang report), mutex spin report, loader log in \EFI\unoq\efiboot.log,
  loader claims /reserved-memory from UEFI.
- Usable RAM on the board dropped from 1777 to 1639 MiB with the bigger
  kernel/ramdisk image. Mostly the ramdisk: since a0cc52d its frames go
  back to the pool once root is up (board 1757 -> 1800 MiB).

## Hardware ports in progress
- GENI UART (sys/dev/qcom/qcuart.c, port of OpenBSD qcuart + engine
  setup, QUP clocks in qcgcc.c, pinctrl in qctlmm.c): /dev/ttyQ1 = MCU
  link (UART2), /dev/ttyQ2 = Bluetooth (UART3). Verified on the board
  2026-11-19 with the engine's internal loopback (boot option
  `qcuart=loop`): 4 KB random data byte-identical at 115200 and 3000000.
  Still opt-in (boot option `qcuart`, now set in the board's
  loader/entries/unoq.conf). The very first try (2026-11-18) left the
  board off USB; two later boots of the same code attached fine, cause
  not found.
- RPM link (sys/dev/qcom/qcrpm.c: GLINK over the RPM message RAM,
  command handling from OpenBSD qcpas, plus SMD-RPM regulator requests):
  works on the board 2026-11-19, opt-in boot option `qcrpm` (set in the
  board's unoq.conf). Polled, no interrupt; only regulator enable + voltage
  so far (no load votes, no clocks, no disable).
- Bluetooth (WCN3988 on /dev/ttyQ2): `btd` runs it from userland, started by
  rc (`bluetooth=YES`), log in /var/log/btd; `btctl scan|pair|status|input`.
  Works on the board (2026-12-22): firmware at 3 Mbaud in 1.5 s, LE scan,
  pairing with number comparison, keyboards and mice over GATT, reconnecting.
  A terminal for a phone or PC: `btctl accept` on the board, then
  tools/btterm.py on Linux, or an app that knows the Nordic UART Service. It
  is root's shell, so only a device whose number was confirmed on both sides
  gets it, and without `accept` or such a device the board does not advertise.
  About 30 ms per command, 33 kB/s to a Linux laptop; 10 of 10 reconnects.
  Tested over the radio against BlueZ only (as keyboard: tests/bt/blekbd.py,
  and as terminal), not yet with a phone or a bought keyboard. Limits: pairing
  with a passkey and the pre-4.2 method are only tested on the host; keys
  are only reported (`btctl input`).
- Bluetooth sound (2026-12-23): `btctl pair NAME` for a speaker, then
  `btctl play < file` (44.1 kHz, stereo, 16 bit, no header). A2DP with SBC;
  paired speakers are called every 15 s while away, or call us. Measured
  against a Linux PC as the speaker (tests/bt/sink.py): 10 s, 0 packets
  lost, 65 dB; daily use with a Sony SRS-XB12. Programs play through
  /dev/audio0 with OpenBSD's audio(4) interface (sys/dev/audio.c): each open
  is a stream, up to 16 are mixed, always 44.1 kHz stereo 16 bit. `play
  file.wav` converts what is different, `volume 0-100` (or mute, +N, -N) is
  kept in /var/db/volume. The sound goes to btd through /dev/audiosink; when
  no speaker is there an open fails with ENXIO at once. `btctl play` goes
  first and ignores the volume: it is what alarms use. Limits: about 0.2 s
  behind, playing only, one speaker at a time, no PIN pairing,
  and a speaker must send its name in the inquiry answer (or pair by
  address). Searching: LE scanning all the time starves the search for
  classic devices, so it gets 30 of every 100 ms.
- Bluetooth's 2 Mbit/s radio mode does not work on this board: links died
  within a second or crawled at 0.7 kB/s with nearly every long packet
  repeated. btd tells the chip to stay at 1 Mbit/s. Cause not found.
- The Wi-Fi and Bluetooth firmware is Qualcomm's, binary only, and in
  `contrib/firmware` since 2026-12-27. Nobody but Qualcomm can fix or replace
  it: the modem processor only starts what they signed.

- gpio(4) (sys/dev/gpio/gpio.c, OpenBSD port; TLMM ops in qctlmm.c):
  /dev/gpio0 + gpioctl(8) work on the board 2026-11-19. Unoq extension
  GPIOPINBATCH (list of pin ops in one ioctl) drives the duo project's
  SWD flasher: STM32U585 IDCODE/flash/verify work. All 127 pins are
  exposed to root with no per-pin protection (eMMC/UART pins included).
- MCU BOOT0 (gpio37) floats high without the rc lines: the STM32 then
  starts ST's ROM bootloader. rc drives it low and pulses NRST
  (gpio38) at boot.

## Network
- `ecm0` has a link state since 2026-12-24: down when the host closes the
  interface or the bus is suspended for 1.5 s (a PC that is off or asleep
  may still feed the cable). The routes then go to Wi-Fi. Until then the
  board could not be reached at all once the PC was off, with Wi-Fi up.
  Tested by switching the PC's USB port off (sysfs, `portN/disable`).
- Internet downloads (2026-12-24, 20-30 MB from two servers): 11-15 MB/s
  over Wi-Fi, 15-20 MB/s through the PC's bridge. The 2-2.5 MB/s seen before
  do not happen any more; the likely cure is the TCP window fix (1939866).
- USB link is CDC-NCM since 2026-11-21 (was ECM): Windows has a driver
  for it. Measured on the board with Linux cdc_ncm, 50 MiB nc with
  matching hashes: host->board 23.9 MiB/s (ECM ~20), board->host
  11.7 MiB/s (ECM 14-19). Blocks are 16 KiB to the host, 4 KiB from it
  (a 16 KiB limit halved board->host: Linux holds the ACKs back); host
  cdc_ncm tx_timer_usecs made no difference. Since 2026-11-28 the NCM
  endpoints run 16-TRB rings in an uncached page (75cef1d): 100 MiB with
  matching hashes, host->board 28.9 MiB/s, board->host 42 MiB/s. The
  rings must stay uncached; four TRBs share a cache line (see dwc3.c).
- Blocks from the host are 8 KiB with at most 5 frames since
  2026-12-11 (were 4 KiB, no cap). Linux pads a full block to
  dwNtbOutMaxSize, so 4 KiB carried two 1514-byte frames per 4096 bus
  bytes (ncmdebug: 38 MB/s of blocks, 27 MB/s of frames). A bigger block
  alone cost board->host 2-3 MiB/s, because cdc_ncm then collects up to
  40 ACKs per block; wNtbOutMaxDatagrams = 5 removes that. Board, Linux
  host, 100 MiB nc, hashes match (`tests/net/ncm-bench.sh`), A/B
  interleaved on one boot session: 4 KiB 26.4-26.7 in / 36.9-38.9 out,
  8 KiB 32.0-32.4 / 35.5-36.0, 8 KiB + cap 5 32.3-33.6 / 37.2-39.5,
  16 KiB + cap 10 30.6-31.0 / 37.6-39.2. Windows with the new limits is
  not re-tested.
- The "NCM collapse" (0.4-1.5 MiB/s and three hangs, seen 2026-12-03 on
  DEVIN kernels) does not reproduce on master (6ed7b75 kernel), tested
  2026-12-11 on laptop53: direct 10.0.0.x link and duo-netd LAN routing,
  the old usb-bench `nc -l | hassh64` method, after a host-side
  re-enumeration, and 100 MiB each way at once (35 MiB/s combined), no
  hang. DEVIN's own 74e7167 says its uncached NCM data buffers
  (049b335/1cccee3) hung the kernel under NCM load; they never reached
  master. The slow e875b85 run stays unexplained (its
  build tree is gone, so whether it used another checkout's headers
  through absolute obj/ symlinks can't be checked). Host gotchas
  that look like a dead link: ufw drops the board's inbound connections
  (and duo-netd's DHCP relay replies) unless allowed, and
  NetworkManager drops a manual address unless the interface is
  unmanaged.
- SuperSpeed: QMP USB3 PHY, GENI I2C and dwc3 SS are in, opt-in with
  the `usbss` boot option. The link stays in RX_DET and falls back to
  high speed after 15 s. The ANX7625's on-chip firmware is not loaded, so nothing
  switches its Type-C crossbar onto the SoC's SS lane; its registers are
  undocumented. Treated as blocked.
  Exhaustive 2026-12-01 session: OCM never loads (FLASH_LOAD_STA bit7
  stays 0) across a 5 s no-reset wait, 8 GPIO power cycles (both
  XTAL_FRQ_SEL settings 27 MHz/19.2 MHz, vendor and coreboot-slow
  timings, R_BOOT_RETRY kick). Flash-read and JEDEC-ID requests never
  set FLASH_DONE and return constant garbage, so the flash engine is
  dead without the OCM — the SPI flash contents cannot be verified.
  Schematic (ABX00162): ANX7625 digital rails are PMIC L11 (1.0 V) /
  L15 (1.8 V) / fixed 3.0 V, always-on; AVDD1P8V is strapped via 0R
  links to VREG_L15A_1P8V (always-on), and the TPS7A2030 LDO (U3004)
  is a fixed 3.0 V part feeding AVDD3P0V (MIPI/DP analog), gated by
  MUX_LDO_EN — not an OCM supply. The OCM firmware lives in the
  ANX7625's internal flash (no external SPI NOR on the board).
  Stock Arduino kernel has no anx7625 driver, so OCM state on stock
  was never exercised either. GPIO44/45/46 = RESET_N/POWER_EN/
  CABLE_DET confirmed against the schematic GPIO table. Conclusion:
  the chip's boot ROM never loads its OCM — most likely a blank or
  unprogrammable internal flash (firmware is NDA, not in the kernel
  tree); remaining suspects are a dead 27 MHz crystal or an
  undocumented power/clock condition. USB2 (HS NCM ~29/42 MiB/s)
  unaffected: D+/D- do not pass through the ANX crossbar.
  TCPC_SWITCH sweep 2026-12-02 (branch DEVIN-usbss, kernel
  827e08b-dirty): bypass attempt — drove all 144 combos of the
  crossbar registers TCPC_SWITCH_0/1 (0xB4/0xB5 on the TCPC slave
  0x58) with the `anxswitch` boot flag while the DWC3 SS PHY was up
  (`usbss`), one combo per ~260 ms timeout, watching GDBGLTSSM (SS
  stayed in RX_DET: ltssm 0x41090440 for all 144) and the DSTS speed
  field (never SuperSpeed; link fell back to high speed as usual).
  Readback of 0xB4/0xB5 was 0x00 after every write — the registers are
  write-only or owned by the absent OCM, so the writes cannot even be
  confirmed to have landed. No combo produced SuperSpeed: the crossbar
  cannot be steered from the host without the OCM firmware. SS stays
  blocked.
  Stock Linux check 2026-12-19: Arduino's own kernel package
  (linux-image-7.0.0-g122c2c22d838 from apt-repo.arduino.cc, with its
  anx7625, typec and dwc3 modules loaded by udev) booted once through
  the try flag with an NCM gadget: the type-C port registers
  (usb_capability usb3, UDC maximum_speed super-speed) but the link
  came up at high speed (480 Mbit/s, current_speed=high-speed), 29.2
  MiB/s host->board; the ANX7625 read FLASH_LOAD_STA 0 / firmware 0000
  there too.  So stock Linux does not get SuperSpeed on this board
  either; forum boards that report "Firmware ver 1410" have a
  programmed chip.  Host cable/port SS capability not separately
  verified (host has SS root hubs).  Sources in ../resources/usb3-anx7625.
  SETTLED 2026-12-19 with a clean stock flash: Arduino's official
  arduino-flasher-cli 0.5.5 flashed image 20261109-806 (Debian 13,
  kernel 7.2.11-arduino1+), cold boot, jumper removed.  The board
  enumerated at 480 Mbit/s on the PC's USB 2.0 bus; UDC current_speed
  high-speed (maximum super-speed); typec port0 usb_capability usb3;
  anx7625 module bound to 1-0058 but logging nothing (healthy boards
  print "Firmware ver 1410").  Stock firmware, stock kernel, stock
  userland: no SuperSpeed on this unit.  It is the board (ANX7625 OCM
  not running), not unoq.  Do not chase USB3 further on this unit.
  Afterwards unoq was restored from the full eMMC backup (recipe
  below).
  CORRECTION 2026-12-23: "settled" was too strong.  Arduino's driver prints
  "Firmware ver" only as a debug message, so its silence proves nothing.
  The USB-C cable was never checked for SuperSpeed, and every test had the
  board as a device on a PC.  The owners who report 5 Gbit/s use a hub with
  the board as host.  What still points at a faulty chip: its flash engine
  never runs a command and FLASH_LOAD_STA stays 0, also under stock Linux.
  Its 3.0 V LDO is enabled by AVDD1P8V itself (R3024), so it did have power.
  Not tried: a cable known to be SuperSpeed, a powered USB 3 hub under stock
  Linux.  unoq has no USB host mode, so a hub does nothing under it today.
  Sources: ../resources/usb3-anx7625/2026-12-23.
  MEASURED 2026-12-27 with a multimeter, board powered over USB: AVDD3P0V
  2.99 V (U3004 pin 5), AVDD1P8V 1.80 V (R3010, chip side) and AVDD1P0V
  within 0.95-1.05 V (R3011, chip side) are all good, so a missing analog
  rail is ruled out.  Left: the chip itself or crystal Y3001 (0.64 V DC on
  XTAL_OUT; its frequency can't be read with this meter, the UT61E+ needs
  1 Vrms above 1 MHz).
  REGISTER TEST 2026-12-27: the chip's own registers are faulty.  Of the
  32 bytes of its flash write buffer (7e:11-30), 11 don't keep what is
  written, the same 11 at every I2C speed from 2.5 to 185 kHz.  Its product
  ID reads d000 instead of 7625, five of its seven register blocks read
  zero, and no flash command moves a status bit.  A dead crystal alone
  doesn't explain bytes that fail by address, so the chip itself is the
  main suspect.  The vendor firmware, disassembled, uses the same flash
  registers as qci2c.c (33/36/38), and no way to load it over I2C was
  found, so there is no known software fix.  Link R3009, which feeds the
  chip's digital 1.0 V (underside, between the first two 0524P parts under
  JMEDIA, see img/underside/combined.jpg), measures 0.07 ohm, so it is
  intact and every supply reaches the chip.  Verdict: the ANX7625 is
  faulty; this board won't do SuperSpeed.  No healthy chip was available
  for comparison.

  Recovery recipe (tested 2026-12-19): full eMMC user-area backup =
  `dd if=/dev/rsd0c | nc` to the host (../backup/full-*/
  emmc-full.img.zst, sha256 checked on both ends).  Flash mode: jumper
  on the rightmost JCTL pin pair, plug in, lsusb shows 05c6:9008.
  Restore: `qdl --storage emmc prog_firehose_ddr.elf
  rawprogram-restore.xml` with one <program> of 30615552 sectors from
  sector 0 (../resources/flasher/restore/; programmer from Arduino's
  image).  Stock reflash: `arduino-flasher-cli flash unoq <image> --yes`.
- Windows 11 (Tiny11 in QEMU, board passed through, 2026-11-21): UsbNcm
  and the COM port bind with no driver install (Microsoft OS descriptor,
  compatible ID WINNCM); ping, 20 MiB TCP each way with matching hashes.
  Two board bugs found that Linux hosts never trigger: a bus reset in the
  middle of a control transfer left ep0 deaf (now ep0_restart), and
  Windows continues a block that is a multiple of 512 bytes with the next
  one in the same transfer (the parser now walks every block in it).
  Speed through the passthrough was 1.6 MiB/s board->Windows, which
  says more about QEMU's usb-host than the board; not measured on a real
  Windows PC.
- ecm0: no multicast filter; every frame from the host is taken.
- Rare duplicate frames on the ECM link (~1 in 10k) were seen with the
  old standalone responder (removed); not rechecked with ecm0.
- DHCP (2026-11-19, QEMU only so far): /etc/rc runs resolvd and
  dhcpleased and sets `inet autoconf` on ecm0/vio0. An interface without
  a lease after 5 s gets a fallback: ecm0 10.0.0.2/24 plus a default
  route (priority 48) and `nameserver 10.0.0.1 # rc: fallback ecm0` in
  resolv.conf; vio0 only 10.0.2.15/24. dhcpleased keeps trying. A later
  lease is added next to the fallback, and its default route (priority
  8) wins; the fallback address, route and resolv.conf line stay until
  the next boot (rc removes stale `# rc: fallback` lines). With both
  addresses in 10.0.0.0/24, locally started connections may use either
  as source address. Relayed DHCP (unicast offers with giaddr, broadcast
  flag unset, off-link server identifier, unicast renewal through the
  gateway) is tested against tests/net/dhcprelay.py, not a real relay.
  Not run on the board (written before `ecm0` gained link state on
  2026-12-24, see above; boot still waits up to 5 s when the host side
  has no DHCP server).
- resolvd and the libevent programs (dhcpleased, tmux) use the kernel's
  kqueue (OpenBSD kern_event.c, 36d74d7); userland/kqshim is gone.
- dhcpleased (and any program calling setproctitle) died of SIGSEGV
  from 2026-12-19 until 3d6cb98: vm.psstrings pointed at a bare stack
  top, so rc always used the static fallbacks. Fixed; QEMU leases again.
- bpf: `/dev/bpf` is a cloning device (spec_open_clone in
  spec_vnops.c, 255 units). There is no vdevgone(): when an interface
  detaches its bpf descriptors are detached and wake with EIO instead of
  being revoked.
- pledge(2) and unveil(2) are enforced since 2026-12-24 (`kern_pledge.c`,
  OpenBSD's own; `kern_unveil.c`, written for this namei). A program that
  breaks a promise dies of SIGABRT and the console says
  `name[pid]: pledge "promise", syscall N`; N is the number in
  `sys/sys/syscall.h`. After adding a program or a syscall, run
  `sh /usr/tests/smoke.sh /home` (187 commands, in the regression too).
  Differences from OpenBSD: at most 256 unveil rules per process; a file
  whose parent directory was removed can't be opened under unveil; a
  static program may map no code from its first promise on.
- Throughput in QEMU: ~52-59 MB/s guest->host, ~39 MB/s host->guest.
- Board over USB (ecm0, 2026-11-19): host->board 20 MB/s, board->host
  14-19 MB/s (100 MB nc). Fixed: board->host was 1.3 MB/s because
  poll(2) on a socket never got woken (TCP only wakes writers when
  sb_notify() is true, which needs SB_WAIT or a kqueue knote; kqueue was
  not ported yet), so every full send buffer cost poll's 100 ms re-scan nap.
  soo_poll now sets SB_WAIT on a buffer it found not ready.
- Fixed 2026-12-27: when one end of a Unix datagram pair closed, the other end
  got its error (ECONNRESET), but nobody woke it. `poll` noticed only with its
  next look, and a `recv` that was already waiting never came back. `ntpd` ran
  into it at every start. Test: `polltest`.

- tests/net/qemu-dhcp-test.sh passed 13/18 once out of four runs on
  2026-11-19 (which checks failed was not captured); probably a timing
  race in the DHCP relay part. Rerun before trusting a failure.

## Storage
- An eMMC that is never told what is free gets slow: after about 300 ms
  without work every small write took 52-57 ms (EXT_CSD byte 246 said
  "cleaning up needed"). rc runs `fstrim -a` once a day since 2026-12-24;
  a minute after the first one writes were back at 0.4-2 ms. Compare speeds
  only on a card that was trimmed just before. Tried without effect: the
  power-off notification (byte 34), HPI (161), the controller's CLK_PWRSAVE.
  Bytes 162 and 163 (bit 0) can be written only once, ever: don't.
- A power cut: the metadata journal is replayed at the next mount (journal.md).
  Only a partition with 8 MiB behind the file system has one; without it fsck
  repairs, as before. Checked by cutting QEMU's power (tests/fs/powercut.sh,
  trimming all the while) and by resetting the board without syncing, not yet
  by pulling the real card's power.
- With the journal every fsync() commits everything that changed, so programs
  that fsync a lot (databases) are slower than without it.

## IPC / tty
- FIFOs were tested on /tmp (tmpfs) only in this round, not on FFS.
- tmux starts (`tmux new -d`, `tmux ls`) once the UTF-8 ctype table is
  installed (tools/build-locale.sh, LC_CTYPE set in /etc/profile); not
  tested interactively. Programs started outside a login shell have no
  LC_CTYPE and fall back to ASCII.
- sysv_test prints `signal 11` on purpose (the SHM_RDONLY write test).

## Packages (2026-12-26, [pkg.md](pkg.md), [packages.md](packages.md))
- Not tried: anything graphical, `rcctl` with a service that needs a login
  class of its own, and moving to the next OpenBSD release (that needs its
  `libc` in contrib/ first; `/usr/share/pkg/release` follows the libc).
- All test groups of `pkgtest.sh` at once need more than the 3.5 GB root.
- `pkg remove` cannot take out what `pkg setup comp` brought (620 MB).
- `pkg`'s usage line mentions `-d` for `pkg remove` ("and what needs them"),
  but OpenBSD's `pkg_delete(1)` has no `-d` flag.

## Kernel
- top(1)'s memory line has no active/inactive split (there are no page
  queues): every used page counts as active. CPU states come from the
  clock tick (kern.cpustats); spin time is never counted.
- An idle CPU has no clock tick since 2026-12-27. CPU 0 keeps the time, and
  while all four are idle it sleeps until the next timeout, for a second at
  most. The boot option `idletick` brings the old 1000 ticks a second back, to
  compare or to rule this out when something about time looks wrong. It is no
  cooler this way: the idle board has 39 C with and without the ticks.
- Kernel preemption is off unless the boot option `preempt` is there, or
  `preempttest on` was run. It has passed everything so far, but only for hours.
  `preempttest stress` stops threads at every interrupt and hands them to
  another CPU, to find code that can't stand it. In QEMU that needs
  `QEMU_EXTRA="-accel tcg,one-insn-per-tb=on"`: otherwise interrupts never come
  between two instructions of a block, and a kernel with a planted bug passed.
- `fstrim` in an endless loop slows down everybody else on that file system:
  `sharemaptest /home 40` took 7.9 s instead of 5.1 in QEMU. One run of it holds
  the lock for 1-2 ms at a time there.
- Cores can lose their power while idle (PSCI state from the device tree, after
  5 ms without work; CPU 0 stays on, because it keeps the time). It works: 10 000
  times off and on with nothing lost (`idletest stress`). But it is off: over
  3 minutes each, twice, the idle board had 39.4 and 39.1 C without it and 39.2
  and 39.2 C with it, and waking a thread on such a core takes 0.11 ms instead
  of 0.003. Boot option `deepidle`, or `idletest on` while it runs. QEMU has no
  such state, so only the board tests this.
- No giant lock since nogiant step 9: every subsystem has its own locks
  (docs/nogiant.md has the lock map). Board-only drivers (qcuart, gpio,
  SPMI RTC, qcgcc, qcrpm) were checked by reading, not tested on SMP
  hardware yet. kqueue, ptrace and ktrace are implemented.
- Shared file mappings have one set of pages per file since 2026-12-26
  (sys/uvm/uvm_vnode.c), which read(2) and write(2) see too; before, each
  process had its own snapshot. Private mappings still have no page cache:
  the pagedaemon drops clean file pages (read back on the next touch)
  instead of sharing them. A private mapping of a non-executable
  file sees later changes to the file in the pages it had dropped.
  Executable mappings are protected by ETXTBSY instead.
- Fixed 2026-12-26: any user could panic the kernel by writing past 1 GB
  into a file in /tmp (its page table needed 8 MB in one piece, more than
  the allocator has), and filling /tmp left malloc(9) nothing. Now files go
  to 64 GB, and a tmpfs is full (ENOSPC, and df says so) while 1/16 of
  memory is still free. Test: `tmpfstest`.
- `hw.sensors` has the chip's ten temperatures since 2026-12-27 (`sysctl hw.sensors`). Four busy
  cores bring it from 40 to 48 C in 30 s, and to 78 C in half an hour. From 90 C on the CPU clock
  goes down a step a second, and up again below 85 C. The board never got that hot, so this was
  tried with lower limits (60 and 55 C).

- Static Linux binaries linked with Debian's glibc crash at start in the Linux
  translation layer (null pointer). set_robust_list and rseq are not
  implemented; the cause is not confirmed. musl binaries work.
- The first duo_call after a boot timed out once ("MCU did not answer",
  2026-12-22, /dev/ttyQ1); every later call worked. Not reproduced.
- Fixed 2026-12-27: the hang detector reported "in the kernel without switching
  for 5 s" in QEMU while a file of several hundred MB was written. Half of it was
  a false alarm: a program that makes one call after another was hardly ever seen
  outside the kernel. The other half was the flush itself, which now lets others
  run (`sched_pause`). The regression tests look for these reports now; before,
  they searched for the wrong word.
- Wi-Fi (`wcn0`): when the modem processor or its Wi-Fi firmware crashes,
  `modemd` stops it and starts it again; the link is back after about 17 s
  and `wcn0` keeps its settings (since 2026-12-24, tested with a forced
  firmware crash: `tests/wifi/mpssctl crash`). `kill -HUP` to `modemd` does
  the same on purpose. `wifiwatch` still reboots when that doesn't help.
  Two things make a second start work: the RPM is told over its `glink_ssr`
  channel that the modem has stopped (without that the whole chip freezes
  when the modem starts), and nobody touches the Wi-Fi registers meanwhile.
  The first start could fail, too, on a busy boot, until 2026-12-24: the
  modem says hello once, and that got lost when `modemd` opened `/dev/qrtr`
  a moment too late. The kernel keeps it now.
- With USB and Wi-Fi on the same LAN at once, other machines may not reach
  the Wi-Fi address: the PC answers ARP for the LAN on ecm0, so the board
  holds every host at the USB side. Use ecm0's address then; without the PC
  there is no such clash.
- Wi-Fi uses one antenna and up to 80 MHz on 5 GHz, 20 MHz on 2.4 GHz.
  Station mode only: no access point, no monitor mode, no background scan
  for a better access point. Channels are the European ones, fixed in
  `sys/dev/qcom/qcwcn_if.c`.

- The board reset itself once during an upgrade (2026-12-23, kernel of
  76a0d86), while about 80 MB went to the ESP; it repaired its root and came
  back on the known-good kernel.  No message was kept.  Not reproduced: six
  rounds of the same load on the next kernel, which also has the execve()
  fix below, were clean.  Whether that was the cause is not known.
- Fixed 2026-12-27: `fork` gave the child its parent's kqueues, which OpenBSD
  does not. When the parent had exited, closing such a descriptor used freed
  memory, and any program could do that. It showed as a tmux server that
  outlived its session and then hung a CPU at reboot. Test: `kqtest`.
- Fixed 2026-12-23: execve() from a thread that is not the main one freed the
  address space the main thread still pointed to; when the process ended a
  CPU could load the freed page table and panic (thrtest, 1 run in 4-10).

## Build
- Userland build prints ~8 warnings (libcurses fallback.c pointer-sign,
  missing outline_atomic `.S` files in compiler_rt); harmless so far.

## Board state
- One 190 KB orphaned inode on the board's root FFS from before the
  shutdown reap existed; fsck reports it as UNREF FILE.
