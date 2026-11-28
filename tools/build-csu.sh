#!/bin/sh
# crt0.o / crtbegin.o / crtend.o from OpenBSD lib/csu (non-PIC; crt0.o
# also starts dynamically linked programs), crtbeginS.o / crtendS.o (PIC).
set -e
ROOT=$(cd "$(dirname "$0")/.." && pwd)
CSU=$ROOT/obj/mirror/lib/csu
OUT=$ROOT/obj/sysroot/usr/lib
RES=$(clang -print-resource-dir)
CC="clang --target=aarch64-unknown-openbsd -nostdinc -isystem $ROOT/obj/sysroot/usr/include -idirafter $RES/include -O2 -fno-pic -fno-pie -mno-outline-atomics -I$CSU/aarch64 -I$CSU -I$CSU/../../libexec/ld.so -I$CSU/../../libexec/ld.so/aarch64"
BOOTH=boot.h
[ -f "$CSU/aarch64/boot_md.h" ] && BOOTH=boot_md.h
$CC -DBOOT_H=\"$BOOTH\" -c "$CSU/crt0.c" -o "$OUT/crt0.o"
$CC -c "$CSU/crtbegin.c" -o "$OUT/crtbegin.o"
$CC -c "$CSU/crtend.c" -o "$OUT/crtend.o"
# for shared libraries (ld.so, libc.so ...)
$CC -fPIC -DPIC -c "$CSU/crtbeginS.c" -o "$OUT/crtbeginS.o"
$CC -fPIC -DPIC -c "$CSU/crtendS.c" -o "$OUT/crtendS.o"
echo "csu: $OUT/crt0.o crtbegin.o crtend.o crtbeginS.o crtendS.o"
