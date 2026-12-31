#!/bin/sh
# Build the sysroot and OpenBSD libraries (shared by every profile), then
# the profile's root tree, packed as obj/<profile>/ramdisk.cpio (embedded
# into the kernel by `make PROFILE=<profile>`) and obj/<profile>/base.tgz.
# usage: tools/build-userland.sh [profile]      (default: $PROFILE or base)
set -e
cd "$(dirname "$0")/.."
P=${1:-${PROFILE:-base}}
[ -f profiles/$P/userland.sh ] || { echo "no such profile: $P" >&2; exit 1; }
B="python3 tools/bsdbuild.py"
O=obj/$P
R=$O/root

# --- shared: sysroot and libraries -------------------------------------
if [ ! -f obj/mirror/.stamp ] ||
    [ -n "$(find contrib/openbsd patches tools/mkmirror.sh -newer obj/mirror/.stamp)" ]; then
	tools/mkmirror.sh
fi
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
    /usr/share/terminfo "$OLDPWD/contrib/openbsd/share/termtypes/termtypes.master" \
    tic infocmp vt100 vt220 xterm xterm-256color screen screen-256color \
    tmux linux > fallback.c 2>/dev/null)
tools/xcc -O2 -D_XOPEN_SOURCE_EXTENDED -DNDEBUG -I obj/mirror/lib/libcurses \
    -I $G -c $G/fallback.c -o obj/build/libcurses/fallback.o
llvm-ar rcs obj/sysroot/usr/lib/libcurses.a obj/build/libcurses/fallback.o
# Programs that read what strangers send, or check passwords, keep every
# check of OpenBSD's malloc; ssh's own say "S" themselves.
HARD=" ping route dhcpleased resolvd slaacd tcpdump login su nc ntpd "
echo 'const char *const malloc_options = "q";' |
    tools/xcc -O2 -x c -c -o obj/build/hard.o -
mkdir -p obj/host
cc -O2 -o obj/host/hassh64 userland/hassh64/hassh64.c

# --- the profile ---------------------------------------------------------
# drop "list" word...: the list without those words
drop() {
	l=$1; shift
	for w in $l; do
		case " $* " in *" $w "*) ;; *) printf '%s ' "$w" ;; esac
	done
}
fail=""
# extra steps a profile can pick with EXTRAS (or define its own extra_*)
extra_less() {
	$B prog usr.bin/less/less --out $R/usr/bin/less >/dev/null 2>&1 || return 1
	ln -sf less $R/usr/bin/more
}
extra_vi() {
	$B prog usr.bin/vi/build --out $R/usr/bin/vi >/dev/null 2>&1 || return 1
	ln -sf vi $R/usr/bin/ex; ln -sf vi $R/usr/bin/view
	mkdir -p $R/tmp/vi.recover
}
# hassh64 (vendored from ~/projects/hassh): fast checksums, AES path on
# the A53; unoq-verify needs it
extra_hassh64() {
	tools/xcc -O3 -Wall -o $R/usr/bin/hassh64 userland/hassh64/hassh64.c
}
extra_fstrim() {
	tools/xcc -O2 -Wall -Wextra -o $R/usr/sbin/fstrim userland/fstrim/fstrim.c
}
extra_emmcctl() {
	tools/xcc -O2 -Wall -I sys/dev/sdmmc -o $R/usr/sbin/emmcctl userland/emmcctl/emmcctl.c
}
# Qualcomm's firmware for the radios (contrib/firmware/README), as it is and
# with its license, which has to go along
firmware() {	# wlan or qca
	mkdir -p $R/etc/firmware/$1 &&
	(cd contrib/firmware && sha256sum --quiet -c SHA256) &&
	install -m 644 contrib/firmware/$1/* $R/etc/firmware/$1/ &&
	install -m 644 contrib/firmware/LICENSE.* contrib/firmware/NOTICE.* $R/etc/firmware/
}
# Bluetooth: the daemon, its control program and the chip's firmware
extra_btd() {
	tools/xcc -O2 -Wall -Wextra -o $R/usr/sbin/btd userland/btd/*.c obj/build/hard.o -lcrypto -lutil -lm &&
	tools/xcc -O2 -Wall -Wextra -o $R/usr/bin/btctl userland/btctl/btctl.c &&
	firmware qca
}
# Wi-Fi: modemd starts the modem processor, which runs the Wi-Fi firmware
extra_modemd() {
	tools/xcc -O2 -Wall -Wextra -o $R/usr/sbin/modemd userland/modemd/*.c obj/build/hard.o &&
	firmware wlan || return 1
	install -m 755 etc/wifiwatch.sh $R/usr/sbin/wifiwatch
	return 0
}
extra_clocktest() {
	tools/xcc -O2 -Wall -o $R/usr/bin/clocktest tests/time/clocktest.c -lpthread
}
# the clock: ntpd, and the CA certificates its constraints check
extra_ntpd() {
	$B prog usr.sbin/ntpd --hard --out $R/usr/sbin/ntpd >/dev/null 2>&1 || return 1
	ln -sf ntpd $R/usr/sbin/ntpctl
	cp etc/ntpd.conf $R/etc/
	mkdir -p $R/etc/ssl && cp etc/cert.pem $R/etc/ssl/
}
# syslogd(8) and the small part of it that stays root, the rotation of its
# files, and logger(1)
extra_syslogd() {
	$B prog usr.sbin/syslogd/syslogd --hard --out $R/usr/sbin/syslogd >/dev/null 2>&1 &&
	mkdir -p $R/usr/libexec &&
	$B prog usr.sbin/syslogd/syslogd-parent --hard --out $R/usr/libexec/syslogd-parent >/dev/null 2>&1 &&
	$B prog usr.bin/newsyslog --out $R/usr/bin/newsyslog >/dev/null 2>&1 &&
	$B prog usr.bin/logger --out $R/usr/bin/logger >/dev/null 2>&1 || return 1
	cp etc/syslog.conf etc/newsyslog.conf $R/etc/
}
# cron(8) and crontab(1); no setgid crontab, so root's only
extra_cron() {
	$B prog usr.sbin/cron --hard --out $R/usr/sbin/cron >/dev/null 2>&1 &&
	$B prog usr.bin/crontab --hard --out $R/usr/bin/crontab >/dev/null 2>&1 || return 1
	cp etc/crontab $R/etc/
	install -m 755 etc/sendmail.sh $R/usr/sbin/sendmail
}
# OpenSSH: server and client
extra_ssh() {
	mkdir -p $R/usr/libexec $R/etc/ssh
	for f in bin/ssh bin/scp bin/ssh-keygen sbin/sshd libexec/sshd-session \
	    libexec/sshd-auth libexec/sftp-server; do
		$B prog usr.bin/ssh/${f#*/} --out $R/usr/$f >/dev/null 2>&1 || return 1
		llvm-strip $R/usr/$f
	done
	cp etc/ssh/sshd_config $R/etc/ssh/
}
# kernel leak soak (tests/leak, run by tests/leak/qemu-leak.sh)
extra_leaksoak() {
	tools/xcc -O2 -Wall -o $R/usr/bin/leaksoak tests/leak/leaksoak.c -lutil -lpthread
}
# kernel memory accounting report (kern.memstat, docs/leak-audit.md)
extra_kmemstat() {
	tools/xcc -O2 -Wall -o $R/usr/sbin/kmemstat userland/kmemstat/kmemstat.c
}
# time lost waiting for a CPU and for locks (kern.1006)
extra_waitstat() {
	tools/xcc -O2 -Wall -o $R/usr/bin/waitstat userland/waitstat/waitstat.c
}
# GNU mtools (contrib/mtools-*, from the signed GNU tarball): the EFI
# partition; board.sh upgrades go through it
extra_mtools() {
	MT=$(ls -d contrib/mtools-*/ 2>/dev/null | tail -1)
	[ -n "$MT" ] || { echo "mtools: no source in contrib" >&2; return 1; }
	M=obj/build/mtools; mkdir -p $M
	[ -f $M/Makefile ] || (cd $M && "$OLDPWD/$MT/configure" \
	    --host=aarch64-unknown-openbsd CC="$OLDPWD/tools/xcc" CFLAGS=-O2 \
	    --disable-floppyd --without-x >cfg.log 2>&1)
	make -C $M -j8 mtools >$M/mk.log 2>&1 || return 1
	cp $M/mtools $R/usr/bin/mtools
	for l in mattrib mcd mcopy mdel mdeltree mdir mformat minfo mlabel mmd mmove mrd mren mtype; do
		ln -sf mtools $R/usr/bin/$l
	done
}
extra_locale() { tools/build-locale.sh $R; }
# kernel thread tests (tests/thr)
extra_thrtest() {
	tools/xcc -O2 -Wall -o $R/usr/bin/thrtest tests/thr/thrtest.c -lpthread
}
extra_malloctest() {
	tools/xcc -O2 -Wall -Wno-free-nonheap-object -o $R/usr/bin/malloctest tests/malloc/malloctest.c -lpthread
}
extra_idletest() {
	tools/xcc -O2 -Wall -o $R/usr/bin/idletest tests/idle/idletest.c -lpthread
}
extra_polltest() {
	tools/xcc -O2 -Wall -o $R/usr/bin/polltest tests/poll/polltest.c -lpthread -lutil
}
extra_ipctests() { tests/ipc/build.sh $R; }
# ktrace(1)/kdump(1): kdump's ioctl and flag tables are generated from
# the sysroot headers (tools/gen-kdump.sh), its syscall names come from
# OpenBSD's sys/kern/syscalls.c
extra_ktrace() {
	K=contrib/openbsd/usr.bin; G=obj/build/kdump
	mkdir -p $G
	sh tools/gen-kdump.sh $K/kdump obj/sysroot/usr/include $G 2>/dev/null || return 1
	tools/xcc -O2 -o $R/usr/bin/ktrace -I$K/ktrace $K/ktrace/ktrace.c \
	    $K/ktrace/subr.c || return 1
	tools/xcc -O2 -o $R/usr/bin/kdump -I$K/ktrace -I$K/kdump \
	    -idirafter contrib/openbsd/sys $K/kdump/kdump.c \
	    $G/ioctl.c $G/kdump_subr.c $K/ktrace/subr.c $K/kdump/ktrstruct.c
}
# dynamic linking: OpenBSD's ld.so and a shared libc, plus a dynamically
# linked test program (everything else stays static)
extra_dynlink() {
	tools/build-ldso.sh $R/usr/libexec/ld.so >/dev/null || return 1
	$B shlib lib/libc -D YP=no >/dev/null || return 1
	L=obj/sysroot/usr/lib
	ln -sf libc.so.104.0 $L/libc.so
	mkdir -p $R/usr/lib
	cp $L/libc.so.104.0 $R/usr/lib/
	# also ours: it allocates the struct pthread that malloc.patch extends
	$B shlib lib/librthread >/dev/null || return 1
	cp $L/libpthread.so.28.1 $R/usr/lib/
	RES=$(clang -print-resource-dir)
	clang --target=aarch64-unknown-openbsd -nostdinc \
	    -isystem obj/sysroot/usr/include -idirafter $RES/include -O2 -fPIC \
	    -mno-outline-atomics -c tests/dyn/dyntest.c -o obj/build/dyntest.o &&
	clang --target=aarch64-unknown-openbsd -nostdinc -DNOTHREADS \
	    -isystem obj/sysroot/usr/include -idirafter $RES/include -O2 -fPIC \
	    -mno-outline-atomics -c tests/sec/pledgetest.c -o obj/build/pledgetest-dyn.o || return 1
	for i in dyntest pledgetest-dyn; do
		ld.lld -dynamic-linker /usr/libexec/ld.so -z max-page-size=4096 -pie \
		    -L $L -o $R/usr/bin/$i $L/crt0.o $L/crtbegin.o \
		    obj/build/$i.o -lc -lcompiler_rt $L/crtend.o || return 1
	done
}
# pkg(8): OpenBSD's packages.  signify and a small ftp(1) get and check
# OpenBSD's release sets; everything else comes from those, on the board.
extra_pkg() {
	$B prog usr.bin/signify --out $R/usr/bin/signify >/dev/null 2>&1 &&
	$B prog usr.bin/ftp -D COPTS=-DSMALL -D 'LDADD=-ltls -lssl -lcrypto' \
	    --hard --out $R/usr/bin/ftp >/dev/null 2>&1 || return 1
	mkdir -p $R/etc/signify $R/usr/share/pkg
	cp contrib/openbsd/etc/signify/*.pub $R/etc/signify/
	cp userland/pkg/release userland/pkg/*.list $R/usr/share/pkg/
	install -m 755 userland/pkg/pkg.sh $R/usr/sbin/pkg
}
# ptrace(2): exec/step/memory/signals/attach/breakpoints (tests/ptrace)
extra_pttest() {
	tools/xcc -O2 -Wall -o $R/usr/bin/pttest tests/ptrace/pttest.c
}
# kqueue(2) on every filter and file type (tests/kq)
extra_kqtest() {
	tools/xcc -O2 -Wall -o $R/usr/bin/kqtest tests/kq/kqtest.c -lutil
}
# kqueue on ttys/ptys through spec_vnops.c's poll list (tests/kq)
extra_devkqtest() {
	tools/xcc -O2 -Wall -o $R/usr/bin/devkqtest tests/kq/devkqtest.c -lutil
}
# swap: needs a low-memory boot, see tests/swap/swaptest.c
extra_swaptest() {
	tools/xcc -O2 -Wall -o $R/usr/bin/swaptest tests/swap/swaptest.c
}
# lock-free syscalls under SMP: stress checks + bench (tests/glock)
extra_glocktest() {
	tools/xcc -O2 -Wall -o $R/usr/bin/glocktest tests/glock/glocktest.c -lpthread
}
# scheduler: latency under load, fairness, nice, SMP scaling (tests/sched)
# every CPU in fault/mmap/fork paths at once (tests/smp)
# clean file pages dropped and read back, ETXTBSY; see tests/mem/filemaptest.c
extra_filemaptest() {
	tools/xcc -O2 -Wall -o $R/usr/bin/filemaptest tests/mem/filemaptest.c
}

# MAP_SHARED files: one set of pages for all; see tests/mem/sharemaptest.c
extra_sharemaptest() {
	tools/xcc -O2 -Wall -o $R/usr/bin/sharemaptest tests/mem/sharemaptest.c
}

extra_tmpfstest() {
	tools/xcc -O2 -Wall -o $R/usr/bin/tmpfstest tests/fs/tmpfstest.c
}

# what packages need from the kernel; see tests/pkg/abitest.c
extra_abitest() {
	tools/xcc -O2 -Wall -o $R/usr/bin/abitest tests/pkg/abitest.c &&
	tools/xcc -O2 -Wall -Wl,-z,wxneeded -o $R/usr/bin/abitest-wx tests/pkg/abitest.c
}

extra_smpstress() {
	tools/xcc -O2 -Wall -o $R/usr/bin/smpstress tests/smp/smpstress.c -lpthread
}
extra_schedtest() {
	tools/xcc -O2 -Wall -o $R/usr/bin/schedtest tests/sched/schedtest.c
}
# FP registers and the thread pointer over system calls and switches
extra_regtest() {
	tools/xcc -O2 -Wall -o $R/usr/bin/regtest tests/sched/regtest.c
}
# time spent in interrupt handlers
extra_intrload() {
	tools/xcc -O2 -Wall -o $R/usr/bin/intrload tests/irq/intrload.c
}
# wakeups while every CPU is inside the kernel (kernel preemption)
extra_preempttest() {
	tools/xcc -O2 -Wall -o $R/usr/bin/preempttest tests/sched/preempttest.c
}
# libc mem/str routines (Arm Optimized Routines) and copyin/copyout (tests/string)
extra_strtest() {
	tools/xcc -O2 -fno-builtin -Wall -o $R/usr/bin/strtest tests/string/strtest.c
}
# flock(2): lock semantics and blocking wake (tests/flock)
extra_flocktest() {
	tools/xcc -O2 -Wall -o $R/usr/bin/flocktest tests/flock/flocktest.c
}
# racing create/link/rename/unlink of the same names (tests/namerace)
extra_nameracetest() {
	tools/xcc -O2 -Wall -o $R/usr/bin/nameracetest tests/namerace/nameracetest.c
	tools/xcc -O2 -Wall -o $R/usr/bin/unlinkrace tests/namerace/unlinkrace.c
}
# killing and reaping a group of hogs must not stall, SIGKILL ends a process
# that is just being stopped (tests/wait)
extra_reaptest() {
	tools/xcc -O2 -Wall -o $R/usr/bin/reaptest tests/wait/reaptest.c
	tools/xcc -O2 -Wall -o $R/usr/bin/stopkill tests/wait/stopkill.c -lpthread
}
# create/write/unlink cost must stay flat (tests/fs)
extra_churntest() {
	tools/xcc -O2 -Wall -o $R/usr/bin/churntest tests/fs/churntest.c
}
# parent and child stay apart after fork (tests/mem)
extra_hugetest() {
	tools/xcc -O2 -Wall -o $R/usr/bin/hugetest tests/mem/hugetest.c -lpthread
}
extra_thrmemtest() {
	tools/xcc -O2 -Wall -o $R/usr/bin/thrmemtest tests/mem/thrmemtest.c -lpthread
}
extra_forktest() {
	tools/xcc -O2 -Wall -o $R/usr/bin/forktest tests/mem/forktest.c -lpthread
}
# merged disk I/O against sync, delete and truncate (tests/fs)
extra_parreadtest() {
	tools/xcc -O2 -Wall -o $R/usr/bin/parreadtest tests/disk/parreadtest.c -lpthread
}
# reading and writing in each other's way (tests/disk)
extra_rwmix() {
	tools/xcc -O2 -Wall -o $R/usr/bin/rwmix tests/disk/rwmix.c -lpthread
}
# sound: play and volume are one program (/dev/audio0)
extra_play() {
	tools/xcc -O2 -Wall -Wextra -o $R/usr/bin/play userland/play/play.c -lm &&
	ln -sf play $R/usr/bin/volume
}
extra_pledgetest() {
	tools/xcc -O2 -Wall -o $R/usr/bin/pledgetest tests/sec/pledgetest.c -lpthread &&
	mkdir -p $R/usr/tests && cp tests/sec/smoke.sh $R/usr/tests/smoke.sh
}
extra_audiotest() {
	tools/xcc -O2 -Wall -Wextra -o $R/usr/bin/audiotest tests/audio/audiotest.c -lpthread
}
extra_fsynctest() {
	tools/xcc -O2 -Wall -o $R/usr/bin/fsynctest tests/fs/fsynctest.c
}
extra_storetest() {
	tools/xcc -O2 -Wall -o $R/usr/bin/storetest tests/fs/storetest.c
}
# fcntl(2) POSIX record locks (tests/fcntl)
extra_fcntltest() {
	tools/xcc -O2 -Wall -o $R/usr/bin/fcntltest tests/fcntl/fcntltest.c
}
# SIGIO/F_SETOWN/FIOASYNC delivery (tests/sigio)
extra_sigiotest() {
	tools/xcc -O2 -Wall -o $R/usr/bin/sigiotest tests/sigio/sigiotest.c
}
# memory-management checks: MAP_NOREPLACE, mprotect, COW, fault races (tests/mem)
extra_memtest() {
	tools/xcc -O2 -Wall -o $R/usr/bin/memtest tests/mem/memtest.c
	tools/xcc -O2 -Wall -o $R/usr/bin/faultbench tests/mem/faultbench.c
}
# linuxulator: a freestanding Linux-ABI test (raw svc #0, no libc).
# clang's aarch64-linux-gnu target emits a SYSV ELF with no OpenBSD
# marker, so exec tags it PS_LINUX and the linux_sysent table applies.
extra_linux() {
	mkdir -p obj/build
	clang --target=aarch64-linux-gnu -nostdlib -static -ffreestanding \
	    -fno-stack-protector -O2 -c tests/linux/linuxtest.c \
	    -o obj/build/linuxtest.o || return 1
	ld.lld -static -o $R/usr/bin/linuxtest obj/build/linuxtest.o
}
# raw /dev/rvdX I/O: unaligned writes and end-of-partition reads (tests/disk)
extra_rawtest() {
	tools/xcc -O2 -Wall -o $R/usr/bin/rawtest tests/disk/rawtest.c
}
extra_nettests() {
	mkdir -p $R/usr/tests/net
	for t in tests/net/*.c; do
		tools/xcc -O2 -Wall -o $R/usr/tests/net/$(basename $t .c) $t || return 1
	done
}

. profiles/$P/userland.sh
# link flags for programs that need more than libc

rm -rf "${R:?}"; mkdir -p $R/bin $R/sbin $R/usr/bin $R/usr/sbin $R/etc $R/root $R/tmp \
    $R/var/run $R/var/log $R/var/db $R/var/empty $R/var/cron $R/mnt $R/dev
: > $R/var/run/utmp; : > $R/var/log/wtmp
tools/xcc -O2 -Wall -o $R/sbin/init userland/init/init.c
$B prog bin/ksh --out $R/bin/ksh
ln -sf ksh $R/bin/sh

prog() {	# prog srcdir destdir name
	eval "l=\$libs_$3"
	case $HARD in *" $3 "*) l="$l --hard";; esac
	$B prog $1/$3 $l --out $R/$2/$3 >/dev/null 2>&1 || fail="$fail $1/$3"
}
for p in $BIN; do prog bin bin $p; done
for p in $SBIN; do prog sbin sbin $p; done
for p in $USBIN; do prog usr.sbin usr/sbin $p; done
for p in $UBIN; do prog usr.bin usr/bin $p; done
for e in $EXTRAS; do extra_$e || fail="$fail $e"; done

# links for the programs that are in this profile
lnk() {	# lnk target dir name...: only if dir/target was built
	t=$1 d=$2; shift 2
	[ -e $R/$d/$t ] || return 0
	for n; do ln -sf $t $R/$d/$n; done
}
lnk test bin [
lnk chmod bin chgrp
[ -e $R/bin/chmod ] && ln -sf ../bin/chmod $R/sbin/chown
lnk md5 bin sha1 sha256 sha512 cksum
lnk pax bin tar cpio
lnk w usr/bin uptime
lnk pkill usr/bin pgrep
lnk compress usr/bin gzip gunzip gzcat zcat uncompress
lnk uudecode usr/bin b64decode
lnk uuencode usr/bin b64encode
lnk tput usr/bin clear
lnk ping sbin ping6
[ -e $R/sbin/mknod ] && ln -sf ../../sbin/mknod $R/usr/bin/mkfifo
[ -e $R/sbin/dhcpleased ] && mkdir -p $R/var/db/dhcpleased

# /etc: the base files, then the profile's overlay on top
cp contrib/openbsd/etc/protocols contrib/openbsd/etc/services $R/etc/
printf '127.0.0.1\tlocalhost\n::1\t\tlocalhost\n' > $R/etc/hosts
cp etc/rc etc/rc.conf etc/profile etc/master.passwd etc/group etc/login.conf \
    etc/shells $R/etc/
[ -d profiles/$P/etc ] && cp -R profiles/$P/etc/. $R/etc/
chmod 600 $R/etc/master.passwd
echo "$P" > $R/etc/unoq.profile
install -m 755 etc/verify.sh $R/usr/sbin/unoq-verify
install -m 755 etc/welcome.sh $R/usr/bin/welcome
[ -n "$fail" ] && echo "failed:$fail"

# manifest for unoq-verify: hassh64 of every file, from a host build
rm -f $R/etc/unoq.manifest
(cd $R && find . -type f ! -path "./var/*" ! -path "./root/*" ! -path ./etc/master.passwd ! -path ./etc/group ! -path ./etc/shells | sort | while read f; do
	echo "$(../../host/hassh64 -f "$f" | cut -d' ' -f1) ${f#.}"
done) > $O/unoq.manifest
mv $O/unoq.manifest $R/etc/unoq.manifest
(cd $R && find . | bsdcpio -o --format newc -R 0:0 > ../ramdisk.cpio 2>/dev/null)
# the same tree as an OpenBSD-style set, to install or update a disk root
# (no GNU sparse entries: OpenBSD tar unpacks those as GNUSparseFile.0/);
# local state and settings (accounts, shells, *.local, hostname.*, keys) stay as
# they are on an upgrade
bsdtar -C $R --uid 0 --gid 0 --uname root --gname wheel --no-read-sparse \
    --exclude ./var --exclude ./root --exclude ./etc/master.passwd \
    --exclude ./etc/group --exclude ./etc/shells --exclude './etc/*.local' -czf $O/base.tgz .
echo "$P: ramdisk $(du -h $O/ramdisk.cpio | cut -f1), base.tgz $(du -h $O/base.tgz | cut -f1)"
