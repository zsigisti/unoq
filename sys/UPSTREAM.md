# Where the kernel's OpenBSD code comes from

Commit: 01f949d349c4cc057839c0fe64b67481b50684cd (openbsd/src, 2026-11-15)

The same commit as the userland in `contrib/openbsd/README`. Every kernel
file that keeps an `$OpenBSD$` tag (network stack, pf, wg, bpf, kqueue,
ktrace, gpio, fdt, ...) was taken from it, except `sys/kern/kern_event.c`,
which is the older revision 1.207 (upstream has 1.209 at this commit).

Checked on 2026-12-20: of 247 tagged files, 203 are byte-identical to
upstream, 35 are patched at the same revision, kern_event.c is the older
one, and 8 are relocated copies or shims with no upstream path (netcompat/,
qcuart.c, chacha_private.h).

To see what we changed before pulling an upstream fix:

    tools/upstream-diff.sh                    # which files differ, and by how much
    tools/upstream-diff.sh sys/net/bpf.c      # the diff for one file

Upstream copies are cached in `obj/upstream/<commit>/`. To move to a newer
upstream, set `UPSTREAM=<commit>` to compare against it, merge the changes,
then update the Commit line above.
