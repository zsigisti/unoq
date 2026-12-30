# Packages

unoq runs OpenBSD's own arm64 packages, unchanged: about 12 900 of them, from OpenBSD's mirror.
The board needs a network connection and room on `/`.

See [pkg.md](pkg.md) for the full `pkg` command reference, setup internals, mirror
configuration, `rcctl` details and troubleshooting.

```sh
pkg search redis          # what is there
pkg install git python%3  # packages and what they need
pkg remove git
rcctl enable nginx        # start it now and at every boot:
rcctl start nginx
```

`pkg` alone lists every command. The work is done by OpenBSD's `pkg_add`, `pkg_delete` and
`pkg_info`; `pkg` only gives them short names and sets them up. `python%3` means "the Python 3
branch". Where several versions have the same name, `pkg install` asks, or in a script fails and lists
them; then give the full name, as in `pkg install fish-4.9.3` (check with `pkg search fish`).

## The first install

The first `pkg install` runs `pkg setup`. It takes OpenBSD's shared libraries, Perl and the package
tools from the release sets, checks their signatures, and never replaces a file that is already
there. That is about 140 MB installed (it checks for 250 MiB free on `/usr`). Users and groups that
packages expect are added to `/etc/master.passwd` and `/etc/group`; existing ones are left alone.

`pkg setup comp` adds a C and C++ compiler (clang), the linker, the headers and the static
libraries, about 620 MB installed (it checks for 700 MiB free on `/usr`). `gcc`, `g++`, Go and
others are ordinary packages, but `gcc` and `g++` need the headers from `pkg setup comp`.

## What was tried

On the board, 2026-12-26, with `tests/pkg/pkgtest.sh`: **57 `pkg install` packages, 64 of 64
checks passed** (plus `cc`, `c++`, `ar`, `ranlib` and `strip` from `pkg setup comp`). Each package
was given a small job with a known answer; `--version` was enough only for `mc` and `nano`.

The table lists the exact package names passed to `pkg install`:

| Group | Checks | `pkg install` names | Notes |
|---|---|---|---|
| `cli` | 21 | `bash`, `zsh`, `fish`, `git`, `curl`, `wget`, `ripgrep`, `fd`, `fzf`, `jq`, `htop`, `btop`, `mc`, `ncdu`, `tree`, `rsync--`, `socat`, `gawk`, `zstd`, `gmake` | `fish` needs a full version (`pkg search fish`); `git` also runs `git-https`; `mc` checks `--version` only |
| `edit` | 4 | `nano`, `vim--`, `neovim`, `emacs--no_x11` | `nano` checks `--version` only |
| `lang` | 8 | `python%3`, `py3-pip`, `py3-numpy`, `lua%5.4`, `ruby%3.4`, `php%8.4`, `tcc--` | Python runs `python` (threads, ssl, sqlite3, ctypes, asyncio) and `python-mp` (multiprocessing); invoked as `lua54`, `ruby34`, `php-8.4` |
| `jit` | 4 | `node`, `luajit` | Node.js runs `node` (workers), `node-http` and `npm` |
| `big` | 11 | `go`, `gcc`, `g++`, `jdk%21`, `erlang%28`, `elixir`, `cmake`, `ninja` | `gcc` (`egcc`), `g++` (`eg++`) and `cmake` (with `ninja`) need `pkg setup comp`, which also runs `cc`, `cc-static`, `ar` and `c++`; invoked as `/usr/local/jdk-21/bin/java`, `erl28` |
| `net` | 7 | `nginx--`, `redis`, `mosquitto`, `nmap`, `iperf3`, `wireguard-tools`, `caddy` | `redis` needs a full version (`pkg search redis`) |
| `db` | 5 | `sqlite3`, `postgresql-server`, `mariadb-server`, `duckdb`, `restic` | |
| `media` | 4 | `ffmpeg`, `ImageMagick`, `sox`, `flac` | `ffmpeg` encodes and probes H.264 |

```sh
tools/arduq -u put tests/pkg/pkgtest.sh /root/pkgtest.sh
sh pkgtest.sh install db && sh pkgtest.sh run db    # one group; no group: all of them
```

All groups together do not fit on the 3.5 GB root. Install one, run it, remove it.

## Good to know

- **Graphical programs** install, but there is no display to show them on.
- **Redis 8's own configuration** loads four modules that the package does not contain, so the
  service stops right after starting. Put `#` before the `loadmodule` lines in
  `/etc/redis/redis.conf`. OpenBSD's package, not unoq.
- **"needs N MiB free on /"**: `pkg remove` what you do not use, then `pkg clean`.
- **A broken download**: the same `pkg install` again continues. A connection that brings nothing
  for 60 seconds is given up.
- Packages come from the OpenBSD release that our `libc` belongs to (`/usr/share/pkg/release`).
  A newer release's packages need its `libc` first.

## What the kernel had to learn

`abitest` and `sharemaptest` check these; both are in the regression suite.

| | needed by |
|---|---|
| Shared file mappings: one set of pages for every process that maps a file, written back to it | Python's `multiprocessing` and `ctypes`, numpy, tcc |
| Memory that is writable and executable, only for programs marked `wxneeded` | Node.js, Java, Ruby, Erlang |
| Cache maintenance from user mode | every JIT |
| `/dev/fd/N`, `/dev/stdin` | `pkg_add`, shells |
| Program titles set with `setproctitle` | `rcctl check` |
| Per-CPU, per-disk and memory counters | htop, btop |

`libc` and `libpthread` must stay ours: our `malloc` keeps a pointer in `struct pthread`, and
OpenBSD's `libpthread` allocates that structure without room for it. `pkg setup` leaves both alone.
