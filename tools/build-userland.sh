#!/bin/sh
# Build the sysroot, OpenBSD libraries, our init and the base utilities,
# then pack obj/ramdisk.cpio (embedded into the kernel by `make`).
set -e
cd "$(dirname "$0")/.."
B="python3 tools/bsdbuild.py"
R=obj/root

[ -d obj/mirror ] || tools/mkmirror.sh
tools/mksysroot.sh
$B lib lib/libc -D YP=no
$B lib gnu/lib/libcompiler_rt -D BUILD_CLANG=yes
tools/build-csu.sh
for l in libutil libm libz libkvm; do $B lib lib/$l; done

rm -rf $R; mkdir -p $R/bin $R/sbin $R/usr/bin $R/usr/sbin $R/etc $R/root $R/tmp
tools/xcc -O2 -Wall -o $R/sbin/init userland/init/init.c
$B prog bin/ksh --out $R/bin/ksh -D COPTS=-DSMALL -D LDADD=
ln -sf ksh $R/bin/sh

BIN="cat chmod cp date dd df echo expr hostname kill ln ls mkdir mv ps pwd
    rm rmdir sleep stty sync test"
SBIN="dmesg reboot mount"
USBIN="pwd_mkdb"
UBIN="login su w basename cmp cut diff dirname du env false find grep head hexdump id
    nice printf readlink sed seq sort stat tail tee time touch tr true
    uname uniq wc which xargs yes"
fail=""
for p in $BIN; do $B prog bin/$p --out $R/bin/$p >/dev/null 2>&1 || fail="$fail bin/$p"; done
for p in $SBIN; do $B prog sbin/$p --out $R/sbin/$p >/dev/null 2>&1 || fail="$fail sbin/$p"; done
for p in $USBIN; do $B prog usr.sbin/$p --out $R/usr/sbin/$p >/dev/null 2>&1 || fail="$fail usr.sbin/$p"; done
for p in $UBIN; do $B prog usr.bin/$p --out $R/usr/bin/$p >/dev/null 2>&1 || fail="$fail usr.bin/$p"; done
ln -sf ../../bin/test $R/bin/[
ln -sf w $R/usr/bin/uptime
cp etc/rc etc/profile etc/master.passwd etc/group etc/login.conf etc/shells $R/etc/
chmod 600 $R/etc/master.passwd
[ -n "$fail" ] && echo "failed:$fail"
(cd $R && find . | bsdcpio -o --format newc -R 0:0 > ../ramdisk.cpio 2>/dev/null)
echo "ramdisk: $(du -h obj/ramdisk.cpio | cut -f1)"
