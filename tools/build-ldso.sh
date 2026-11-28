#!/bin/sh
# /usr/libexec/ld.so, OpenBSD's dynamic linker (contrib/openbsd/libexec/
# ld.so), built the way its Makefile does: -fpic, no FP, its own syscall
# stubs (DL_SYSCALL), linked -shared -Bsymbolic with its linker script.
# usage: tools/build-ldso.sh OUTFILE
set -e
ROOT=$(cd "$(dirname "$0")/.." && pwd)
L=$ROOT/obj/mirror/libexec/ld.so
S=$ROOT/obj/mirror/lib/libc/string
A=$ROOT/obj/mirror/lib/libc/arch/aarch64
O=$ROOT/obj/build/ldso
OUT=${1:-$ROOT/obj/base/root/usr/libexec/ld.so}
RES=$(clang -print-resource-dir)
mkdir -p $O
# the Makefile's -D'DEF_WEAK(x)=asm("")' ..., which sh can't pass in $CC
cat > $O/defs.h <<'DEFS'
#define DEF_WEAK(x)	asm("")
#define DEF_STRONG(x)	asm("")
#define DEF_BUILTIN(x)	asm("")
DEFS
CC="clang --target=aarch64-unknown-openbsd -nostdinc \
    -isystem $ROOT/obj/sysroot/usr/include -idirafter $RES/include \
    -O2 -fpic -march=armv8-a+nofp+nosimd -mno-outline-atomics \
    -fno-builtin -fno-stack-protector -I$L -I$L/aarch64 -I$A -I$A/.. \
    -DDO_CLEAN_BOOT -D__OpenBSD__ -include $O/defs.h \
    -Dstrsep=_dl_strsep -Dstrlcat=_dl_strlcat -Dstrlen=_dl_strlen"
objs=
for f in $L/aarch64/ldasm.S $L/boot.c $L/loader.c $L/resolve.c $L/dlfcn.c \
    $L/dl_printf.c $L/aarch64/rtld_machine.c $L/path.c $L/util.c $L/sod.c \
    $S/strsep.c $L/strtol.c $L/dir.c $L/library_subr.c $L/dl_uname.c \
    $L/dl_dirname.c $S/strlcat.c $S/strlen.c $L/trace.c $L/malloc.c \
    $L/reallocarray.c $L/tib.c $A/string/ffs.S $L/library.c; do
	o=$O/$(basename ${f%.*}).o
	case $f in *.S) $CC -D_STANDALONE -c $f -o $o ;; *) $CC -c $f -o $o ;; esac
	objs="$objs $o"
done
for s in close exit fstat getdents getentropy getthrid issetugid kbind \
    mimmutable mmap mprotect munmap open pledge pinsyscalls read __realpath \
    __set_tcb sysctl thrkill utrace write; do
	printf '\t.file "dl_%s.c"\n#include "SYS.h"\nDL_SYSCALL(%s)\n' $s $s |
	    $CC -D_STANDALONE -x assembler-with-cpp -c - -o $O/dl_$s.o
	objs="$objs $O/dl_$s.o"
done
mkdir -p $(dirname $OUT)
ld.lld -e _dl_start --shared -Bsymbolic --no-undefined \
    --version-script=$L/Symbols.map -T $L/aarch64/ld.script -o $OUT $objs
# only relative relocations may remain (it relocates itself before
# anything else works)
if llvm-readelf -Wr $OUT | grep -E '^[0-9a-f]' | grep -qv R_AARCH64_RELATIVE; then
	echo "build-ldso: $OUT has non-relative relocations" >&2
	exit 1
fi
echo "ld.so: $OUT"
