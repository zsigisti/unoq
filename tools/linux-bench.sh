#!/bin/sh
# Run benchmarks under stock Linux on the board, once, hands-free.
#
# Boots Arduino's own Debian kernel (from the eMMC backup taken before
# Debian was removed, ../backup/esp.tgz) with a RAM-only initramfs: its
# initrd plus /bench-init and the given static aarch64 Linux binaries.
# The known-good loader starts it through the try flag (stand/efiboot:
# a flag file naming an image and command line), so the flag is gone
# before Linux runs: whatever Linux does, the next reset is unoq again.
# bench-init mounts the ESP, runs bench.sh, writes the output to
# \EFI\lxbench\out\ and reboots; this script then fetches it.
#
# usage: tools/linux-bench.sh <bench.sh> <outdir> [file ...]
#   bench.sh  shell script run by Linux's busybox sh in / with $OUT set
#             (the output directory on the ESP); files land in /
#   outdir    where the results go on the host
#   LXB_OVERLAY=dir   a tree to lay over the root (Debian packages, programs)
set -e
cd "$(dirname "$0")/.."
[ $# -ge 2 ] || { sed -n 2,17p "$0"; exit 2; }
script=$1; outdir=$2; shift 2
CON=tools/con.py
ESPDEV=/dev/sd0i
W=obj/lxbench
BK=../backup/esp.tgz
KV=7.0.0-g122c2c22d838
MID=f182f7e1bba34e8cba957f11b0f11612

mkdir -p $W
if [ ! -f $W/linux ]; then
	tar -xzf $BK -C $W ./$MID/$KV/linux ./$MID/$KV/initrd.img-$KV
	mv $W/$MID/$KV/linux $W/linux
	mv $W/$MID/$KV/initrd.img-$KV $W/initrd.debian
	rm -rf $W/$MID
fi
rm -rf $W/root && mkdir -p $W/root
(cd $W/root && zstd -dc ../initrd.debian | cpio -idm --quiet)
cp "$script" $W/root/bench.sh
for f in "$@"; do cp "$f" $W/root/; done
date +%s > $W/root/now
[ -z "$LXB_OVERLAY" ] || cp -a "$LXB_OVERLAY/." $W/root/
cat > $W/root/bench-init <<'EOF'
#!/bin/sh
export PATH=/usr/sbin:/usr/bin:/sbin:/bin
# the unpacked Debian initrd has no mount points (its /init makes them)
mkdir -p /proc /sys /dev /run
mount -t proc proc /proc
mount -t sysfs sysfs /sys
mount -t devtmpfs devtmpfs /dev
# unoq arms the Qualcomm watchdog (30 s bite) and it can survive the reboot into
# Linux; qcom-wdt sees it running and the watchdog core keeps petting it
modprobe qcom-wdt 2>/dev/null || modprobe qcom_wdt 2>/dev/null
# no battery behind the clock: left at 1970, git finds every file newer than
# its index and reads them all again at each status and commit
date -s @$(cat /now) >/dev/null
mkdir -p /esp /tmp
i=0
while [ ! -b /dev/mmcblk0p67 ] && [ $i -lt 60 ]; do sleep 1; i=$((i+1)); done
mount -t vfat /dev/mmcblk0p67 /esp && {
	export OUT=/esp/EFI/lxbench/out
	rm -rf $OUT; mkdir -p $OUT
	{ uname -a; date; nproc; cat /proc/cmdline; head -20 /proc/cpuinfo
	  cat /proc/meminfo | head -3; } > $OUT/system.txt 2>&1
	cd / && sh /bench.sh > $OUT/bench.log 2>&1
	dmesg > $OUT/dmesg.txt
	echo done > $OUT/DONE
	sync; umount /esp; sync
}
reboot -f
EOF
chmod +x $W/root/bench-init $W/root/bench.sh
(cd $W/root && find . | cpio -o -H newc --quiet | zstd -q -10 -T0 -f -o ../initrd)

# try flag: image, command line, initrd (served over LoadFile2)
opts='rdinit=/bench-init clk_ignore_unused pd_ignore_unused audit=0 panic=5 quiet'
printf '\\EFI\\lxbench\\linux\n%s\n\\EFI\\lxbench\\initrd\n' "$opts" > $W/try
$CON put $W/linux /tmp/lx.linux
$CON put $W/initrd /tmp/lx.initrd
$CON put $W/try /tmp/lx.try
# mtools asks on the console when a name exists (mmd on an existing
# directory even with -o) and waits forever: -D s/o and stdin from
# /dev/null so a clash never turns into a hang
$CON sh "set -e; E=$ESPDEV
mmd -D s -i \$E ::/EFI/lxbench </dev/null 2>/dev/null || true
mcopy -D o -i \$E /tmp/lx.linux ::/EFI/lxbench/linux </dev/null
mcopy -D o -i \$E /tmp/lx.initrd ::/EFI/lxbench/initrd </dev/null
mdeltree -i \$E ::/EFI/lxbench/out </dev/null 2>/dev/null || true
mcopy -D o -i \$E /tmp/lx.try ::/EFI/unoq/try </dev/null
rm /tmp/lx.linux /tmp/lx.initrd /tmp/lx.try; sync" 300
echo "linux-bench: rebooting into Linux once"
$CON sh 'reboot' 5 >/dev/null 2>&1 || true
sleep 20
$CON wait ${LXB_WAIT:-1800}
mkdir -p "$outdir"
files=$($CON sh "mdir -b -i $ESPDEV ::/EFI/lxbench/out" 60 | tr -d '\r' |
    sed -n 's|.*/out/||p')
[ -n "$files" ] || { echo "linux-bench: no results on the ESP" >&2; exit 1; }
for f in $files; do
	$CON sh "mcopy -o -i $ESPDEV ::/EFI/lxbench/out/$f /tmp/lxo.$f" 60 >/dev/null
	$CON get /tmp/lxo.$f "$outdir/$f" >/dev/null
	$CON sh "rm /tmp/lxo.$f" 10 >/dev/null
done
echo "linux-bench: results in $outdir: $files"
