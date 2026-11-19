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
for l in libutil libm libz libkvm libevent libpcap; do $B lib lib/$l; done
$B lib lib/librthread	# libpthread.a
tools/build-tls.sh	# libcrypto/libssl/libtls: nc(1) links them
# curses, with common terminal descriptions compiled in (no terminfo db)
$B lib lib/libcurses
G=obj/build/libcurses/gen
(cd $G && sh "$OLDPWD/obj/mirror/lib/libcurses/tinfo/MKfallback.sh" \
    /usr/share/terminfo "$OLDPWD/../src/share/termtypes/termtypes.master" \
    tic infocmp vt100 vt220 xterm xterm-256color screen screen-256color \
    tmux linux > fallback.c 2>/dev/null)
tools/xcc -O2 -D_XOPEN_SOURCE_EXTENDED -DNDEBUG -I obj/mirror/lib/libcurses \
    -I $G -c $G/fallback.c -o obj/build/libcurses/fallback.o
llvm-ar rcs obj/sysroot/usr/lib/libcurses.a obj/build/libcurses/fallback.o

rm -rf $R; mkdir -p $R/bin $R/sbin $R/usr/bin $R/usr/sbin $R/etc $R/root $R/tmp \
    $R/var/run $R/var/log $R/var/db $R/mnt $R/dev
: > $R/var/run/utmp; : > $R/var/log/wtmp
tools/xcc -O2 -Wall -o $R/sbin/init userland/init/init.c
$B prog bin/ksh --out $R/bin/ksh
ln -sf ksh $R/bin/sh

BIN="cat chmod cp date dd df echo expr hostname kill ln ls md5 mkdir mv pax ps pwd
    rm rmdir sleep stty sync test"
SBIN="dmesg reboot mount umount disklabel fdisk newfs fsck fsck_ffs mount_ffs dumpfs
    mknod ping ifconfig route dhcpleased"
USBIN="pwd_mkdb arp dhcpleasectl tcpdump gpioctl"
UBIN="login su w mg top tput basename cmp compress cut diff dirname du env false find grep head hexdump id
    nice printf readlink sed seq sort stat tail tee time touch tr true
    uname uniq uudecode uuencode wc which xargs yes
    ipcs ipcrm script tmux netstat nc"
fail=""
for p in $BIN; do $B prog bin/$p --out $R/bin/$p >/dev/null 2>&1 || fail="$fail bin/$p"; done
for p in $SBIN; do $B prog sbin/$p --out $R/sbin/$p >/dev/null 2>&1 || fail="$fail sbin/$p"; done
for p in $USBIN; do $B prog usr.sbin/$p --out $R/usr/sbin/$p >/dev/null 2>&1 || fail="$fail usr.sbin/$p"; done
for p in $UBIN; do $B prog usr.bin/$p --out $R/usr/bin/$p >/dev/null 2>&1 || fail="$fail usr.bin/$p"; done
# resolvd calls kevent(2) itself: kqueue emulated over poll (userland/kqshim)
tools/xcc -O2 -Wall -c userland/kqshim/kqshim.c -o obj/build/kqshim.o &&
    llvm-ar rcs obj/sysroot/usr/lib/libkqshim.a obj/build/kqshim.o &&
    $B prog sbin/resolvd -l kqshim --out $R/sbin/resolvd >/dev/null 2>&1 ||
    fail="$fail sbin/resolvd"
mkdir -p $R/var/db/dhcpleased $R/var/empty
ln -sf ../../bin/test $R/bin/[
ln -sf w $R/usr/bin/uptime
ln -sf ../../sbin/mknod $R/usr/bin/mkfifo
for l in sha1 sha256 sha512 cksum; do ln -sf md5 $R/bin/$l; done
ln -sf pax $R/bin/tar; ln -sf pax $R/bin/cpio
for l in gzip gunzip gzcat zcat uncompress; do ln -sf compress $R/usr/bin/$l; done
ln -sf uudecode $R/usr/bin/b64decode; ln -sf uuencode $R/usr/bin/b64encode
$B prog usr.bin/less/less --out $R/usr/bin/less >/dev/null 2>&1 || fail="$fail less"
$B prog usr.bin/vi/build --out $R/usr/bin/vi >/dev/null 2>&1 || fail="$fail vi"
ln -sf less $R/usr/bin/more; ln -sf vi $R/usr/bin/ex; ln -sf vi $R/usr/bin/view
ln -sf tput $R/usr/bin/clear
# kernel thread tests (tests/thr)
tools/xcc -O2 -Wall -o $R/usr/bin/thrtest tests/thr/thrtest.c -lpthread || fail="$fail thrtest"
# hassh64 (vendored from ~/projects/hassh): fast checksums, AES path on the A53
tools/xcc -O3 -Wall -o $R/usr/bin/hassh64 userland/hassh64/hassh64.c || fail="$fail hassh64"
tools/xcc -O2 -Wall -I sys/dev/sdmmc -o $R/usr/sbin/emmcctl userland/emmcctl/emmcctl.c || fail="$fail emmcctl"
# GNU mtools (../ext/mtools-*, signature-checked tarball): the EFI partition
MT=$(ls -d ../ext/mtools-*/ 2>/dev/null | tail -1)
if [ -n "$MT" ]; then
	M=obj/build/mtools; mkdir -p $M
	[ -f $M/Makefile ] || (cd $M && "$OLDPWD/$MT/configure" \
	    --host=aarch64-unknown-openbsd CC="$OLDPWD/tools/xcc" CFLAGS=-O2 \
	    --disable-floppyd --without-x >cfg.log 2>&1)
	make -C $M -j8 mtools >$M/mk.log 2>&1 && cp $M/mtools $R/usr/bin/mtools || fail="$fail mtools"
	for l in mattrib mcd mcopy mdel mdeltree mdir mformat minfo mlabel mmd mmove mrd mren mtype; do
		ln -sf mtools $R/usr/bin/$l
	done
else
	fail="$fail mtools(no source in ../ext)"
fi
tools/build-locale.sh $R || fail="$fail locale"
tests/ipc/build.sh $R || fail="$fail tests/ipc"
# network tests (tests/net) and the databases netstat/nc look names up in
mkdir -p $R/usr/tests/net
for t in tests/net/*.c; do
	tools/xcc -O2 -Wall -o $R/usr/tests/net/$(basename $t .c) $t || fail="$fail $t"
done
cp ../src/etc/protocols ../src/etc/services $R/etc/
printf '127.0.0.1\tlocalhost\n::1\t\tlocalhost\n' > $R/etc/hosts
cp etc/rc etc/profile etc/master.passwd etc/group etc/login.conf etc/shells $R/etc/
chmod 600 $R/etc/master.passwd
install -m 755 etc/verify.sh $R/usr/sbin/unoq-verify
[ -n "$fail" ] && echo "failed:$fail"
# manifest for unoq-verify: hassh64 of every file, from a host build
mkdir -p obj/host
cc -O2 -o obj/host/hassh64 userland/hassh64/hassh64.c
rm -f $R/etc/unoq.manifest
(cd $R && find . -type f ! -path "./var/*" ! -path "./root/*" ! -path ./etc/master.passwd ! -path ./etc/group | sort | while read f; do
	echo "$(../host/hassh64 -f "$f" | cut -d' ' -f1) ${f#.}"
done) > obj/unoq.manifest
mv obj/unoq.manifest $R/etc/unoq.manifest
(cd $R && find . | bsdcpio -o --format newc -R 0:0 > ../ramdisk.cpio 2>/dev/null)
# the same tree as an OpenBSD-style set, to install or update a disk root
# local state and settings stay as they are on an upgrade
bsdtar -C $R --uid 0 --gid 0 --uname root --gname wheel \
    --exclude ./var --exclude ./root --exclude ./etc/master.passwd \
    --exclude ./etc/group -czf obj/base.tgz .
echo "ramdisk: $(du -h obj/ramdisk.cpio | cut -f1), base.tgz: $(du -h obj/base.tgz | cut -f1)"
