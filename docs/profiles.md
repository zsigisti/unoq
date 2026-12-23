# Profiles

The OS is a base system plus specialized builds on top of it. `PROFILE=<name>`
picks one; the default is `base`.

    make profiles                         list them
    tools/build-userland.sh relay         root tree, ramdisk, base.tgz
    make PROFILE=relay                    kernel + EFI loader
    PROFILE=relay tools/board.sh upgrade  both, installed on the board

| profile | what it is |
|---|---|
| base  | the full development system (tests, tmux, duo autostart) |
| relay | WireGuard exit for the fracture edge: wg(4), pf NAT, kill switch |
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
- anything else the profile's own steps install (the relay's `relayctl`).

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

## relay

Sidelined on 2026-12-23: kept and still built, not being worked on.

The relay dials out over WireGuard to fracture-a, so it needs no open port
where it's plugged in. fracture-a sends selected traffic into the tunnel, and
the relay forwards it, NATed, out of its uplink. So that traffic leaves from
the relay's IP. pf (`/etc/pf.conf`) refuses everything else coming from the
tunnel: private and LAN ranges, the relay's own addresses, and any connection
to the relay itself. The one exception is ping to its wg0 address, for health
checks. The relay can't be used to reach the network it sits in.

Uplink: USB Ethernet over the board's USB-C port, CDC-NCM (`ecm0` on the
board; the name stayed from the older ECM link). Linux (`cdc_ncm`), macOS,
OpenWrt (`kmod-usb-net-cdc-ncm`) and Windows 10 2004+/11 (UsbNcm, picked
by the board's Microsoft OS descriptor, no driver install) all have it.
Most ISP routers, the Technicolor gateway included, use their USB port for
storage only and won't see it as a network card.

- **OpenWrt router**: install `kmod-usb-net-cdc-ncm` and add `usb0` to
  the `lan` bridge. The relay then gets a normal LAN lease from the router.
- **Linux PC**: duo-netd (`../duo/host/net`) relays DHCP to the home
  router, or NATs 10.0.0.0/24. Without either, rc falls back to 10.0.0.2
  via 10.0.0.1.
- **Windows PC**: the board shows up as a network adapter ("UsbNcm Host
  Device") and a COM port. For internet, share the PC's own connection
  with it (adapter properties, Sharing tab, Internet Connection Sharing):
  Windows then hands the board a 192.168.137.x lease.

Setting one up:

1. `PROFILE=relay tools/board.sh upgrade` (the board's base install
   becomes the relay; local `*.local` files and accounts stay).
2. On the edge: `profiles/relay/fracture-import.sh 1` shows the plan,
   `... 1 --apply` makes it: interface `wgr1` (UDP 51831, 10.50.1.1/30,
   own key made on the edge), a policy route for traffic from 10.50.1.1 and
   `rsocks1`, a SOCKS5 lane on 10.40.0.1:1083 for wg1 peers (VPN clients,
   datasaver) that goes out through the relay. OCI's security list must
   also allow UDP 51831 in; that's a console change.
3. On the relay: `relayctl init 203.0.113.137:51831 <edge key> 10.50.1.2/30
   10.50.1.1`, as the import script prints it. The private key is made on
   the relay and stays there (`/etc/hostname.wg0`, mode 600). Give the
   printed public key to the import script.
4. `relayctl show` shows the handshake, traffic, pf states and forwarding.

`tests/relay/qemu-relay-test.sh` checks all of it with two QEMU guests (one
of them playing the edge): handshake, ping, a 16 MiB hashed upload through
the exit, pf's NAT mapping, and refusals for private ranges and the relay
itself.

Limits: one exit relay per edge interface and port; the edge resolves DNS
itself (socks5h on the edge), so lookups don't go through the relay; the
relay tunnels and NATs IPv4 only (the stack has IPv6, link-local by
default); pf logs nothing (no pflog yet).
