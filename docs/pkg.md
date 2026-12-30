# Using `pkg`

`pkg` (`/usr/sbin/pkg`, source in `userland/pkg/pkg.sh`) installs and manages OpenBSD's prebuilt
`arm64` packages on unoq. It wraps OpenBSD's own `pkg_add(1)`, `pkg_delete(1)` and `pkg_info(1)`
with one-time setup, short subcommand names, `ldconfig` refreshes, and exit-status fixes.

For the list of packages tested on the board and what the kernel needed to run them, see
[packages.md](packages.md).

## Quick start

The board needs a network connection and free space on `/`.

```sh
pkg search redis          # find packages on the mirror
pkg install git python%3  # install packages and their dependencies
pkg list                  # list installed packages
pkg remove git            # remove a package
pkg clean                 # remove unused dependencies
```

Run `pkg` alone (or `pkg help`, `-h`, `--help`) to print its command summary.

## Commands

| Command | Alias | Root | Auto-setup | Underlying command | What it does |
|---|---|---|---|---|---|
| `pkg install NAME...` | `add` | yes | if needed | `pkg_add "$@"`, then `/sbin/ldconfig -R` | Install packages and dependencies |
| `pkg remove NAME...` | `delete` | yes | if needed | `pkg_delete "$@"` | Remove installed packages |
| `pkg search WORD` | | no* | if needed | `pkg_info -Q "$1"` | Search the mirror for names containing `WORD` |
| `pkg list [ARGS...]` | | no* | if needed | `pkg_info -A "$@"` | List all installed packages, including internal/auto-installed ones |
| `pkg info NAME...` | | no* | if needed | `pkg_info "$@"` | Show package details (installed or on the mirror) |
| `pkg files NAME` | | no* | if needed | `pkg_info -L "$1"` | List files installed by an installed package |
| `pkg which FILE` | | no* | if needed | `pkg_info -E "$1"` | Show which installed package owns `FILE` |
| `pkg upgrade [ARGS...]` | | yes | if needed | `pkg_add -u "$@"`, then `/sbin/ldconfig -R` | Upgrade installed packages to newer builds |
| `pkg clean` | | yes | if needed | `pkg_delete -a` | Remove dependencies no longer needed by any package |
| `pkg setup` | | yes | directly | downloads `base80.tgz`, `xbase80.tgz` | One-time install of OpenBSD shared libs, Perl and package tools |
| `pkg setup comp` | | yes | base first | downloads `base80.tgz`, `comp80.tgz` | Add clang/c++, linker, headers and static libraries |
| `pkg help` | `-h`, `--help` | no | no | | Print usage and exit `0` |

\* Read-only commands do not need root once `pkg setup` has finished. Before that, they still
trigger setup, which requires root.

Extra flags are forwarded straight to `pkg_add`, `pkg_delete` or `pkg_info`. For example,
`pkg install -I ...` passes `-I` (non-interactive mode) to `pkg_add`, as `tests/pkg/pkgtest.sh`
does.

> **Note:** `pkg`'s own usage line prints `remove NAME... (and what needs them: -d)`, but
> OpenBSD's `pkg_delete(1)` has no `-d` flag. Use `pkg remove` with explicit package names (or
> `pkg_delete` options from `man pkg_delete`), followed by `pkg clean` (`pkg_delete -a`) to drop
> unused dependencies.

## Choosing package names

OpenBSD packages often have branches or flavors:

- **Branches (`%`)**: select a version branch, e.g. `python%3`, `lua%5.4`, `ruby%3.4`, `php%8.4`,
  `jdk%21`, `erlang%28`.
- **Flavors (`--`)**: `NAME--` selects the default (empty) flavor when several flavors exist,
  e.g. `rsync--`, `vim--`, `tcc--`, `nginx--`; `NAME--FLAVOR` selects a specific flavor, e.g.
  `emacs--no_x11`.
- **Ambiguous stems**: when several versions share a name (for example `fish` or `redis`),
  `pkg install` asks interactively, or fails in non-interactive runs and lists the matches. Check
  with `pkg search` and pass the full name, e.g. `pkg install fish-4.9.3`.

Unlike bare `pkg_add`, which exits `0` when a package is missing or ambiguous, `pkg install`
inspects the output for `Can't find` and `Ambiguous:` and exits `1` in those cases. On any
non-zero exit from `pkg_add`, it leaves already-installed packages in place and prints a reminder
that re-running the same command continues.

`pkg upgrade` passes `pkg_add -u`'s exit status through after running `/sbin/ldconfig -R`.

## First-time setup and compilers

The first `pkg` command (other than `help`) runs `pkg setup` if `/var/db/pkg-setup/base` does not
match the release in `/usr/share/pkg/release` (currently `8.0`). You can also run `pkg setup`
explicitly.

What `pkg setup` does:

1. Checks for at least **250 MiB** free on `/usr` (installed size is about 140 MB).
2. Downloads `SHA256.sig`, `base80.tgz` and `xbase80.tgz` in parallel from the mirror in
   `/etc/installurl` (using `/tmp` while it has more than 1,000,000 KiB free, otherwise `/var/tmp`).
3. Verifies both tarballs with `signify -Cq -p /etc/signify/openbsd-80-base.pub -x SHA256.sig`.
4. Unpacks only the paths listed in `/usr/share/pkg/base.list` and `/usr/share/pkg/xbase.list`
   with `pax -rvz -k -pe -s ',^.*_p\.a$,,'`:
   - `-k` never overwrites an existing file, so unoq's own binaries and libraries (`libc`,
     `libpthread`, patched `ftp`) stay in place.
   - Profiling archives (`*_p.a`) are skipped.
   - Signals `INT`, `TERM` and `HUP` are ignored during unpack so files are not left truncated.
5. Adds missing users and groups from `/var/sysmerge/etc.tgz` to `/etc/master.passwd` and
   `/etc/group` (leaving existing entries and `root` alone), copies missing `openssl.cnf`,
   `x509v3.cnf` and `man.conf`, and runs `pwd_mkdb -p /etc/master.passwd`.
6. Creates standard directories packages expect (`/etc/ssl`, `/usr/local/*`, `/var/db/pkg`,
   `/var/www/*`, etc.).
7. Patches `/usr/libdata/perl5/OpenBSD/Paths.pm` so `compute_osversion` returns `8.0` instead of
   parsing `unoq` from `kern.version`.
8. Runs `/sbin/ldconfig /usr/local/lib /usr/X11R6/lib`, sanity-checks `perl -e 1`, and writes
   `8.0` to `/var/db/pkg-setup/base`.

`pkg setup comp` builds on that:

- Runs `pkg setup` first if base setup is not recorded yet.
- Checks for at least **700 MiB** free on `/usr` (installed size is about 620 MB).
- Downloads and verifies `base80.tgz` and `comp80.tgz`.
- Unpacks `/usr/share/pkg/comp.list` (headers, static libraries minus `*_p.a`, clang resource
  files, `pkgconfig`, `/usr/share/mk`, `yacc`, `flex`, `objdump`, `readelf`, `ranlib`, `libtool`,
  `lldb`, etc.) and `/usr/share/pkg/cc.list` (`crt*.o`, `libcompiler_rt.a`, `libLLVM.so.*`, `cc`,
  `c++`, `clang`, `clang++`, `ld*`, `ar`, `nm`, `objcopy`, `size`, `strings`, `strip`, `LT.pm`).
- Records `8.0` in `/var/db/pkg-setup/comp`.

`pkg remove` cannot uninstall files added by `pkg setup` or `pkg setup comp`.

## Services (`rcctl`)

`pkg setup` installs OpenBSD's `/usr/sbin/rcctl` and `/etc/rc.d/rc.subr`.

```sh
rcctl enable nginx
rcctl start nginx
rcctl check nginx
```

`/etc/rc` reads unquoted values written by `rcctl` (`pkg_scripts` and `*_class`, `*_execdir`,
`*_flags`, `*_logger`, `*_rtable`, `*_timeout`, `*_user`) from `/etc/rc.conf`,
`/etc/rc.conf.profile` and `/etc/rc.conf.local`. On boot, after running
`ldconfig /usr/local/lib /usr/X11R6/lib`, `/etc/rc` starts every executable script in
`$pkg_scripts` in the background. On shutdown (`reboot` or `halt`), `/etc/rc shutdown` stops them
in reverse order.

Services requiring a custom login class in `/etc/login.conf` have not been tested.

## Configuration and environment

| Path | Role |
|---|---|
| `/usr/share/pkg/release` | OpenBSD release matching unoq's `libc` (currently `8.0`). A newer release's packages require updating `libc` first |
| `/etc/installurl` | Mirror base URL. Created with `https://cdn.openbsd.org/pub/OpenBSD` if missing or empty; the first non-comment line is used |
| `/etc/signify/openbsd-80-base.pub` | Public key used by `pkg setup` to verify release sets |
| `/etc/signify/openbsd-80-pkg.pub` | Public key used by `pkg_add` to verify packages |
| `/usr/share/pkg/*.list` | File lists (`base.list`, `xbase.list`, `comp.list`, `cc.list`) unpacked by `pkg setup` |
| `/var/db/pkg-setup/base`, `comp` | Markers storing the release for which setup completed |
| `/var/db/pkg` | OpenBSD package database |

- **PATH**: `/etc/profile` and `/etc/login.conf` both include `/usr/local/bin` and
  `/usr/local/sbin`.
- **Locale**: `/etc/profile` sets `LC_CTYPE=en_US.UTF-8`. Programs started outside a login shell
  (for example from `/etc/rc` or a non-login command) fall back to ASCII unless `LC_CTYPE` is set.
- **Shared libraries**: `pkg install` and `pkg upgrade` run `/sbin/ldconfig -R`, and `/etc/rc`
  runs `ldconfig /usr/local/lib /usr/X11R6/lib` at boot.
- **Stalled downloads**: unoq's `/usr/bin/ftp` (`patches/openbsd/ftp.patch`) times out after 60
  seconds with no incoming data during TLS handshake or reads, so a silent network drop does not
  hang `pkg_add`. `pkg setup` runs `pax -k`, so the patched `ftp` is never overwritten.

## Troubleshooting and tips

- **`needs N MiB free on /usr`**: remove unused packages with `pkg remove ...`, then run
  `pkg clean`. Keep in mind the 3.5 GB root does not hold all `pkgtest.sh` groups at once.
- **Disk fills up during `pkg setup`**: `pkg` deletes any file that `pax` reported `No space
  left` on so a partial file is not kept by the next run; free space and run `pkg setup` again.
- **Interrupted or broken download**: re-run the same `pkg install` command to continue.
- **Redis 8 stops right after starting**: OpenBSD's `/etc/redis/redis.conf` loads four modules
  the package does not ship. Comment out the `loadmodule` lines.
- **Graphical programs**: they can install (X11 shared libraries are part of `pkg setup`), but
  unoq has no display.
- **Verify on the board**: `tests/pkg/pkgtest.sh` installs and exercises the tried packages one
  group at a time (see [packages.md](packages.md#what-was-tried)):
  ```sh
  tools/arduq -u put tests/pkg/pkgtest.sh /root/pkgtest.sh
  sh pkgtest.sh install db && sh pkgtest.sh run db
  ```
- **Foreign packages on the host**: `tools/pkgxlate.py` is an unrelated host-side helper for
  staging `.deb`/`.rpm`/`.pkg.tar.*` archives; it is not used by `pkg`.
