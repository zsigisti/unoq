# The metadata journal

After a power cut the next mount replays the journal and the file system is
whole again, mounted read-write, without fsck. The code is
`sys/ufs/ffs/ffs_journal.c`, the disk format `sys/ufs/ffs/journal.h`.

## Where it is

In the space the partition has left behind the file system. `newfs` leaves
1/16 of a partition of 128 MiB or more, at most 64 MiB; `newfs -s` chooses
the size by hand. The first read-write mount makes the journal if there are
8 MiB or more. Without the room, the file system works as before, and fsck
repairs it after a power cut.

To `fsck_ffs` and to a kernel without the journal it is a plain FFS2.

## What it does

- Changed metadata (inodes, directories, indirect blocks, cylinder group
  maps, the superblock) stays in memory until it is in the journal.
- A commit happens between operations: every 5 seconds, on `sync` and
  `fsync`, and when much is waiting. It first writes the file data, so an
  inode on the disk never points at blocks that were not written.
- The blocks then go home whenever the buffer cache gets to them.
- Blocks freed by a removed or shortened file can be used again only after
  the next commit. `df` counts them as free at once.
- Removed files that are still open are listed in the journal and freed at
  the replay.

File data is not journaled. What was `fsync`ed is there after a power cut;
what was not may be missing or zero.

## After a power cut

The kernel says `ffs: /dev/sd0a: journal replayed, 7 blocks`. `rc` mounts the
other file systems first and runs fsck only on one that still came up
read-only.

Mount a file system before running fsck on it by hand: fsck does not know the
journal, and what it writes makes the journal void.

A journal is not used if the file system was written since (by a kernel
without the journal, or by fsck). Then fsck repairs, as before.

## Cost

Bulk reading and writing is as fast as without the journal. An `fsync` costs
more: it commits everything that changed, with two cache flushes. In QEMU a
program that `fsync`s every file did about half as many.

## Testing

`tests/fs/powercut.sh` kills QEMU while files are written, moved, truncated
and removed, then mounts a copy of the disk and checks that `fsck_ffs -fn`
finds nothing. On the board (2026-12-31) the CPU was reset in the middle of
such a load without syncing (`reboot -nq`): the journal was replayed, every
`fsync`ed file was whole and `fsck_ffs -fn` found nothing. Pulling the power,
where the card can lose its write cache, has not been tried.
