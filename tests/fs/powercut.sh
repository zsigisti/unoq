#!/bin/bash
# Pull the plug on a disk-root system again and again while it writes, and
# see that it always comes back by itself: root and /home read-write, no
# file lost that nobody was touching or that was fsync()ed, and nothing for
# fsck to do once the journal is replayed (checked on a copy of the disk).
# Kills QEMU, so everything the guest wrote before the cut is there in
# order; what a real eMMC loses from its own cache is not covered.
#
#   tests/fs/powercut.sh [cuts per lane] [lanes]     (after make)
#   KEEP=1 leaves the images and logs behind
cd "$(dirname "$0")/../.." || exit 1
cuts=${1:-5} lanes=${2:-4} P=${PROFILE:-base}
T=$(mktemp -d "${TMPDIR:-/tmp}/powercut.XXXXXX")
[ -n "$KEEP" ] && echo "in $T" || trap 'rm -rf "$T"' EXIT

# start <dir> <log>: QEMU on dir's disk, console from dir/in
start() {
	timeout 200 qemu-system-aarch64 -M virt,gic-version=3,acpi=off \
	    -cpu cortex-a53 -smp 4 -m 1G -bios /usr/share/edk2/aarch64/QEMU_EFI.fd \
	    -nographic -no-reboot -monitor none -serial stdio \
	    -drive "format=raw,file=fat:$1/esp,readonly=on" \
	    -global virtio-mmio.force-legacy=false \
	    -drive "if=none,id=d0,format=raw,discard=unmap,file=$1/disk.img" \
	    -device virtio-blk-device,drive=d0 < "${3:-/dev/null}" > "$2" 2>&1 &
	q=$!
}
# waitfor <pattern> <log> <seconds>: 0 seen, 1 QEMU ended or time is up
waitfor() {
	for ((i = 0; i < $3 * 5; i++)); do
		grep -aq "$1" "$2" && return 0
		kill -0 $q 2>/dev/null || { grep -aq "$1" "$2"; return; }
		sleep 0.2
	done
	return 1
}
esp() { mkdir -p "$1"; cp -r obj/$P/esp "$1/"; echo "$2" > "$1/esp/cmdline.txt"; }

# --- a disk with this build's system on it
esp "$T/base" "panic=reboot"
truncate -s 1G "$T/base/disk.img"
mkfifo "$T/base/in"
start "$T/base" "$T/install.log" "$T/base/in"
exec 3> "$T/base/in"
waitfor ':~# ' "$T/install.log" 90 || { echo "FAIL no prompt"; exit 1; }
cat >&3 <<'G'
printf '/ 700M\n/home 200M\n' > /tmp/t; disklabel -A -w -T /tmp/t vd0
newfs -q /dev/rvd0a; newfs -q /dev/rvd0b; mount /dev/vd0a /mnt
cd / && pax -rw -pe bin sbin etc usr var root /mnt; mkdir -p /mnt/dev /mnt/tmp /mnt/home /mnt/mnt
echo '/dev/vd0a / ffs rw 1 1' > /mnt/etc/fstab; echo '/dev/vd0b /home ffs rw 1 2' >> /mnt/etc/fstab
cat > /mnt/etc/rc.local <<'R'
chk() { (cd / && find bin sbin usr/bin usr/libexec -type f | sort | xargs md5 -q | md5); }
[ -s /root/sum ] || { chk > /root/sum; sync; }
[ "$(chk)" = "$(cat /root/sum)" ] && s=same || s=CHANGED
for d in /root /home; do echo x > $d/probe 2>/dev/null && s="$s rw" || s="$s RO"; done
# files a program fsync()ed before the cut
for d in /root /home; do fsynctest check $d/fsy | tail -5 > /tmp/k; grep -q '^KEPT' /tmp/k || { cat /tmp/k; s="$s LOST"; }; done
echo "UP: $s"
for d in /root /home; do fsynctest write $d/fsy & done
for w in 1 2 3; do for d in /root /home; do
(while :; do
	mkdir -p $d/w$w; i=0
	while [ $i -lt 25 ]; do
		dd if=/dev/zero of=$d/w$w/f$i bs=3k count=$((i % 9 + 1)) 2>/dev/null
		mv $d/w$w/f$i $d/w$w/g$i; ln $d/w$w/g$i $d/w$w/h$i; i=$((i + 1))
	done
	rm -rf $d/w$w
done) & done; done
for d in /root /home; do
# big files (indirect blocks), cut short and removed; directories moving
# about; removed files that are still open
(while :; do
	dd if=/dev/zero of=$d/big bs=64k count=200 2>/dev/null
	dd if=/dev/zero of=$d/big bs=1k count=1 2>/dev/null
	dd if=/dev/zero of=$d/big bs=64k count=40 seek=100 conv=notrunc 2>/dev/null
	rm $d/big
done) &
(mkdir -p $d/p1 $d/p2; while :; do
	mkdir $d/p1/sub && mv $d/p1/sub $d/p2/sub && rmdir $d/p2/sub
	ln -s $d/p1 $d/p2/l; rm $d/p2/l
done) &
(dd if=/dev/zero of=$d/open bs=64k count=20 2>/dev/null; exec 5< $d/open; rm $d/open; sleep 1000) &
done
(while :; do sync; sleep 1; done) &
# a block trimmed too early would come back full of zeros
(while :; do fstrim -v -m 0 -a > /tmp/t 2>&1; echo "TRIM $? $(tail -1 /tmp/t)"; done) > /dev/console &
R
cd /; umount /mnt && echo INSTALL''ED; reboot
G
waitfor '^INSTALLED' "$T/install.log" 150 || { tail -20 "$T/install.log"; echo "FAIL install"; exit 1; }
wait $q; exec 3>&-

# mount the copy (the journal is replayed), unmount, check: any question
# fsck asks is a fault
esp "$T/check" "panic=reboot"
checked() { # <image> <log>
	local d=${1%/*} ok=1
	mkdir -p "$d/check"; cp -r "$T/check/esp" "$d/check/"
	cp --sparse=always "$1" "$d/check/disk.img"
	rm -f "$d/check/in"; mkfifo "$d/check/in"
	start "$d/check" "$2" "$d/check/in"
	exec 4> "$d/check/in"
	waitfor ':~# ' "$2" 90 || ok=
	cat >&4 <<'G'
for p in a b; do mount /dev/vd0$p /mnt && umount /mnt; fsck_ffs -fn /dev/rvd0$p; done; echo CHECK''ED; reboot
G
	waitfor '^CHECKED' "$2" 90 || ok=
	wait $q; exec 4>&-
	[ "$(grep -ac 'Phase 5' "$2")" = 2 ] &&
	    ! grep -aqE '\? no|CANNOT|UNEXPECTED|run fsck' "$2" && [ -n "$ok" ]
}

# --- the cuts
lane() {
	d=$T/l$1; RANDOM=$((${SEED:-1} * 100 + $1)); bad=0 repaired=0
	esp "$d" "root=vd0a panic=reboot"
	cp --sparse=always "$T/base/disk.img" "$d/disk.img"
	for ((c = 0; c <= cuts; c++)); do
		up=
		for boot in 1 2 3; do
			log=$d/$c.$boot.log
			start "$d" "$log"
			waitfor '^UP: ' "$log" 90 && { up=1; break; }
			kill -9 $q 2>/dev/null; wait $q 2>/dev/null
			grep -aq 'repaired, rebooting' "$log" && repaired=$((repaired + 1))
		done
		got=$(tr -d '\r' < "$log" | grep -a '^UP: ')
		if [ -z "$up" ] || [ "$got" != "UP: same rw rw" ] ||
		    grep -aq 'panic: ' "$d"/$c.*.log; then
			echo "FAIL lane $1 cut $c: ${got:-did not come up} ($log)"
			bad=1; tr -d '\r' < "$log" | tail -25
			kill -9 $q 2>/dev/null; break
		fi
		sleep $((RANDOM % 4 + 1)).$((RANDOM % 10))
		kill -9 $q; wait $q 2>/dev/null
		if ! checked "$d/disk.img" "$d/$c.check.log"; then
			echo "FAIL lane $1 cut $c: fsck after replay ($d/$c.check.log)"
			bad=1; tr -d '\r' < "$d/$c.check.log" | grep -a -B3 '?' | head -40
			break
		fi
	done
	[ $bad = 0 ] && echo "PASS lane $1: $cuts cuts, $repaired root repairs"
	return $bad
}
pids= rc=0
for ((l = 1; l <= lanes; l++)); do lane $l 2>/dev/null & pids="$pids $!"; done
for p in $pids; do wait $p || rc=1; done
exit $rc
