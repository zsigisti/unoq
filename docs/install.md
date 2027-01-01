# The installer

With the board plugged into a Linux PC:

```sh
curl -fsSL https://raw.githubusercontent.com/zsigisti/unoq/main/install.sh | bash
```

It finds the board, takes the latest release from GitHub, makes a backup on the PC and installs.
Options go behind `bash -s --`:

| | |
|---|---|
| `--check` | look at the board and the release, change nothing |
| `-y`, `--yes` | don't ask before an update; wait for a release that is building |
| `--wipe` | don't ask before Arduino's Linux is replaced |
| `--backup DIR` | where backups go (default `~/unoq-backup`) |
| `--no-wait` | don't ask to wait for a newer commit, take the latest release |
| `--force` | install even if the board has this release already |
| `--keep N` | after an update, delete all but the N newest update backups in the backup directory |
| `--restore DIR` | put an update's backup back, see [Going back](#going-back) |
| `--arduq`, `--no-arduq` | install the `arduq` command without asking, or don't offer it |

The PC needs `python3` and `curl`, and `adb` for a board with Arduino's Linux. With `zstd` the
backups are smaller and faster than with `gzip`. `sudo` is used only when it has to be: to open
the board's console, or to set up the cable's network.

**Which release.** Every commit gets a release, once it has been built and the installer's tests
have installed and updated it in QEMU; that takes about 15 minutes. If the newest commit
has none yet, the installer asks whether to wait for it. If its build or a test failed, it takes the latest release there is.

**The download** has to match the sha256 published with the release. Without one the installer stops.
That finds a damaged download, not a release somebody else put on GitHub.

**Ctrl-C** is safe at any time: while something is written that must not be cut off, the
installer finishes that first. It then says what state the board is in. Every run leaves a log in
`~/.local/state/unoq`, without passwords; the last 10 are kept.

**arduq** is offered when the PC doesn't have it: a shell on the board, commands, copying files.
It goes into `~/.local/share/unoq`, with a link in `~/.local/bin`.

## A board that runs unoq

1. The files (`/`, and `/home` where it is a partition of its own) and the boot partition are
   copied to the PC and read back.
2. The new system is unpacked (`tools/unpack.sh`) and every file checked. What you changed
   stays as it is, see below.
3. The new kernel is started once. Only when it answers and has the disk does it become the default.
   Otherwise the old programs are put back too, and the board is as it was.

Before any of it the installer checks that the board has room. The files an update replaces stay
in `/var/unoq-old` until the new kernel has proved itself. If the cable is pulled before that, start
the installer again: it finishes the update or undoes it.

**Your changes.** An update only replaces files that are still as a release shipped them
(`/etc/unoq.manifest` has their hashes). `/home`, `/root`, `/var`, accounts, packages and the
files you added are not touched.

- A file you edited or removed stays that way, a program as well as a setting. If the release
  changed it too, its version is put next to yours as `FILE.new`; the installer names both.
- A symlink that exists stays.
- Everything in `/etc`, and every directory, keeps the owner and mode you gave it.

A removed symlink comes back: releases keep no record of them.

An update does not touch the partitions. A board installed before 2026-12-31 keeps its separate
`/home`, and its file systems have no [journal](journal.md).

Tested on a board on 2026-12-31: about 2 minutes with 1.6 GB in use, with edited files in
`/etc` kept.

## A board with Arduino's Linux

> [!WARNING]
> This erases Arduino's Linux. It has been tested in QEMU only (`tests/install/qemu-install.sh`),
> not yet on a real board.

1. Over `adb`, unoq is put next to Arduino's Linux on the boot partition and started once, from
   memory. Its loader puts the old boot setting back before the kernel runs, so a reset brings
   Arduino's Linux back.
2. The whole eMMC is copied to the PC and checked. Nothing on it is in use, so the copy is a clean
   one. The PC needs as much free space as the eMMC is big.
3. Only now is the disk written. The boot setting is first: from then on the board starts unoq from
   memory. Then the two Linux partitions become one, `/`, and the system is unpacked.

If it is interrupted during step 3, start it again, also after a reset: the board runs unoq from
memory, and the installer goes on. It makes a new backup if Arduino's Linux is still whole.

## Going back

An update's backup goes back onto a board that still starts with

```sh
curl -fsSL https://raw.githubusercontent.com/zsigisti/unoq/main/install.sh |
    bash -s -- --restore ~/unoq-backup/20261231-102754-files
```

It checks the backup, backs up what is on the board now, and replaces the files and the kernel; the
kernel gets one trial start, as in an update. Files added since the backup stay. This has been
tested in QEMU only.

Every backup has a `RESTORE.txt` with the commands for the other cases. For Arduino's Linux without your old files,
[Arduino's own flasher](https://docs.arduino.cc/tutorials/uno-q/update-image/) is the easy way.

Backups hold passwords and keys, Wi-Fi's among them; the directory is readable only by you.
Old ones are only deleted with `--keep N`, and never the image of a whole eMMC. `--keep` can't
tell boards apart: with more than one, give each its own `--backup` directory.

## Tests

`tests/install/test_install.py` needs no board. `tests/install/qemu-install.sh RELEASEDIR` installs
once in QEMU and keeps the disk as it was at every step of the writing; each of those is then
started and finished, as after a power cut. Other parts cover an update, one whose kernel
doesn't start, one that was cut off, and `--restore`. CI runs all of it before a release.
