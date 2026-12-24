# Kernel memory leak audit

Status 2026-12-19. How to see where kernel memory goes, how the soak test
decides that something leaks, and what the audit found.

## Tools

`kmemstat` (base image, /usr/sbin) prints the kernel's memstat report,
sysctl `kern.200` (sys/sys/memstat.h, built by sys/kern/kern_memstat.c):
free pages, malloc totals, bucket slabs, buffer cache, processes, every
pool.

    kmemstat        the summary
    kmemstat -s     plus every malloc call site with live objects, and who
                    holds how many pages of the page allocator (programs'
                    memory, page tables, buffers: nothing else counts them)
    kmemstat -a     plus call sites whose objects are all freed
    kmemstat -d     write and drop the buffer cache first (root)

malloc charges every allocation to its call site (return address, a
1024-slot table, the slot index kept in the allocation header). The
sites are kernel text addresses; on the build host `tools/kmemsym.py`
names them from `obj/<profile>/kernel.elf` and diffs two saved reports.
The boot option `memstat=<secs>` logs a one-line summary to the console
periodically, for long soaks on the board.

## The soak test

`tests/leak/leaksoak.c` (in the base image as `leaksoak`) runs each
workload W times to warm up, takes snapshot A, runs it N times, takes
B, N more times, takes C. A snapshot is `kmemstat -d -s`: the buffer
cache is written and emptied first, so a full cache does not look like
a leak. Caches (name cache, pool slabs, TCP state, the FFS inode cache)
fill during warm-up and then hold; a leak grows in both rounds. A call
site or pool that grows by at least N/4 in both rounds, or free pages
that drop by N/4 in both rounds beyond what malloc's slabs took, fails
the workload.

    tests/leak/qemu-leak.sh [leaksoak args]     boot QEMU, soak, name the sites
    tests/leak/lanes.sh                         all of it, three QEMUs at once (4 min)
    LEAK_FFS=1 tests/leak/qemu-leak.sh          also soak the file workloads on
                                                a fresh FFS (overwrites obj/disk.img)
    tests/leak/qemu-leak.sh -n 100 selfcheck    leaks on purpose: must say LEAK

Workloads: fork/exec (static and dynamic), threads, pipes, socketpairs,
fd passing, TCP, UDP, routing sockets, ptys, FIFOs, files (also unlinked
while open or mapped), directories, kqueue, SysV IPC, signals, mmap, COW
over fork, ptrace, ktrace, record locks, sysctl. `create_keep` (only when
named) creates files and keeps them, to check the inode cache cap.

## Findings

- **Loader: 128 MiB lost on every try boot** (85f992a). The loader read
  `unoq.efi` into a buffer it never freed, and the kernel saw it as
  reserved. This was the board's "usable RAM 1777 -> 1639 MiB" drop.
  Takes effect once a fixed loader is `good.efi`.
- **FFS kept every inode ever looked up until unmount.** A `find` over
  /home grew the kernel by one vnode and one inode per file, for good.
  Unused clean inodes now stay as a cache of at most physmem/128 per
  mount (about 4k on 2 GiB), dropped least recently used first. An
  inode is only dropped when nothing can still refer to it: no
  references, not modified, no FIFO buffer, bound socket, mount, record
  lock or kqueue note.
- **ffs_sync could use a freed inode.** It walked the inode list while
  writing inodes, and a write can sleep while another thread frees an
  inode (last close of a removed file). It now holds a reference across
  each write and rescans after it.
- **ffs_mountfs freed garbage on its error path**: `fs_maxcluster` came
  from the on-disk superblock. It is cleared before anything can fail.

Result 2026-12-19, QEMU, 4 CPUs, 2 GiB: 34 workloads on tmpfs plus 9 on
FFS, 0 leaked; `selfcheck` reports its planted leak. Not yet soaked on
the board.
