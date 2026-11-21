#!/bin/sh
# Symlink mirror of contrib/openbsd for bmake: identical except that
# Makefiles use bmake's :tl where OpenBSD make's :L means lowercase.
set -e
ROOT=$(cd "$(dirname "$0")/.." && pwd)
SRC=$ROOT/contrib/openbsd
M=$ROOT/obj/mirror
rm -rf "$M"; mkdir -p "$M/gnu"
for d in lib bin sbin usr.bin usr.sbin libexec include share distrib etc; do
	[ -d "$SRC/$d" ] && cp -as "$SRC/$d" "$M/$d"
done
for d in lib usr.bin usr.sbin; do
	[ -d "$SRC/gnu/$d" ] && cp -as "$SRC/gnu/$d" "$M/gnu/$d"
done
ln -s "$SRC/gnu/llvm" "$M/gnu/llvm"
[ -d "$SRC/gnu/gcc" ] && ln -s "$SRC/gnu/gcc" "$M/gnu/gcc"
ln -s "$SRC/sys" "$M/sys"
find "$M" -type l \( -name 'Makefile*' -o -name '*.inc' -o -name '*.mk' \) |
while read -r f; do
	t=$(readlink "$f"); rm "$f"
	sed 's/:L}/:tl}/g' "$t" > "$f"
done
echo "mirror at $M"
