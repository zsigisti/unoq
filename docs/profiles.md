# Profiles

The OS is a base system plus specialized builds on top of it. `PROFILE=<name>`
picks one; the default is `base`.

    make profiles                         list them
    tools/build-userland.sh infer         root tree, ramdisk, base.tgz
    make PROFILE=infer                    kernel + EFI loader
    PROFILE=infer tools/board.sh upgrade  both, installed on the board

| profile | what it is |
|---|---|
| base  | the full development system (tests, tmux, duo autostart) |
| infer | AI inference box; for now the base system under its own name |

## What a profile is

`profiles/<name>/` holds up to four things. A profile builds on base by
including base's files and editing them; nothing is copied.

- `kernel.mk`: `KOPTIONS` (optional kernel parts, see `KOPT_ALL` in the
  Makefile: `wg`, `pf`), `KSRCS_DROP` (kernel sources left out) and
  `KCFLAGS_PROFILE`. Each option gets a config(8)-style count header in
  `obj/<name>/include/<option>.h` (`#define NPF 1`), which shadows the 0
  default in `sys/netcompat/`, and its sources (`KOPT_SRCS_<option>`) are
  only built when it is on.
- `userland.sh`: the OpenBSD programs per directory (`BIN`, `SBIN`,
  `USBIN`, `UBIN`) and `EXTRAS`, the `extra_*` build steps (in
  `tools/build-userland.sh`, or defined by the profile itself). `drop LIST
  WORD...` removes words from a list.
- `etc/`: copied over the base `/etc`. `rc.conf.profile` holds the
  profile's settings; `rc.profile` runs at the end of boot.
- anything else the profile's own steps install.

`wg` (WireGuard) and `pf` (the firewall) are in no profile since 2026-12-27,
when the relay profile, the only one that used them, was deleted. So nothing
builds or tests them now. To get them back, a profile needs `KOPTIONS += wg pf`
and `pfctl` in `SBIN`; the relay itself is in the history up to 9fb2eb2.

The OpenBSD userland sources and GNU mtools the build uses are vendored in
`contrib/` (see `contrib/README`); nothing outside this tree is read.
Libraries, the sysroot and host tools are built once in `obj/` and shared.
Everything a profile builds goes to `obj/<name>/`. The build id (`uname -v`)
and `kern.version` carry the profile name, and `/etc/unoq.profile` holds it.

## Boot settings

`/etc/rc` reads `/etc/rc.conf` (base defaults, documented there), then
`/etc/rc.conf.profile`, then `/etc/rc.conf.local`. The last one is the place
for local changes: base.tgz upgrades never ship or overwrite `*.local`, the
accounts or `/var`.

Interfaces are configured the OpenBSD way from `/etc/hostname.<if>`: each
line is ifconfig arguments, `dhcp` hands the interface to dhcpleased, and
`!cmd` runs a command. Interfaces in `net_ifs` without such a file get DHCP.
The other `hostname.*` files (tunnels) run once the uplink is up. With
`pf=YES` the rule set loads before any interface. If it doesn't load, a
block-all set with only lo0 and ecm0 open takes its place. If pf can't run at
all, forwarding stays off and no tunnel comes up.
