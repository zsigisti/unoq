#!/bin/sh
# eMMC DMA check on the board, over the USB console (tools/con.py).
# Run it on a kernel booted as an A/B "try" (board.sh upgrade), so a bad
# DMA path costs one reset.  Read-only on the raw disk: the raw root
# partition and the ESP are only read; writes happen only inside a
# scratch file on the mounted /home file system.
#
#   tools/emmc-test.sh [MiB to read, default 256]
#
# Steps: driver state; PIO vs DMA read speed; DMA vs PIO data (hassh64);
# write/readback of a scratch file in /home with DMA, read again by PIO;
# finally an injected DMA error must fall back to PIO with correct data
# (DMA then stays off until the next reboot).
cd "$(dirname "$0")/.."
MB=${1:-256}
CON=tools/con.py
RAW=/dev/rsd0a		# root partition (read only here)
ESP=/dev/rsd0i		# EFI partition: small, rarely written
fails=0
b() { $CON sh "$1" "${2:-300}"; }
# kernel messages share the console: keep them out of captured results
v() { b "$1" "${2:-300}" | tr -d '\r' | grep -v '^\[ *[0-9.]*\] '; }
ok() { echo "PASS $*"; }
bad() { echo "FAIL $*"; fails=$((fails + 1)); }

$CON wait 30 || exit 1
echo "== driver state"
b "dmesg | grep -E 'sdhc|smmu'"
st=$(v "emmcctl stat")
echo "$st"
case "$st" in
*mode=dma*) ;;
*)	echo "eMMC is not on DMA (see reason= above): nothing more to test"
	exit 1 ;;
esac

echo "== read speed, $MB MiB from $RAW"
for m in pio dma; do
	b "emmcctl $m >/dev/null" || { bad "emmcctl $m"; exit 1; }
	echo "-- $m:"
	v "dd if=$RAW of=/dev/null bs=1m count=$MB 2>&1 | tail -1" 900
done

# The root file system is mounted, so a block may change between two
# reads: P1 D1 P2 D2; DMA is wrong only if the PIO reads agree with each
# other and a DMA read disagrees with them.
hashes() {	# <dev> <count>
	for m in pio dma pio dma; do
		b "emmcctl $m >/dev/null"
		v "dd if=$1 bs=1m count=$2 2>/dev/null | hassh64" 900
	done
}
cmp4() {	# <what> <p1> <d1> <p2> <d2>
	if [ "$2" = "$3" ] || [ "$4" = "$5" ]; then
		ok "$1: DMA read equals PIO read ($3)"
	elif [ "$2" = "$4" ]; then
		bad "$1: PIO reads agree ($2), DMA reads differ ($3, $5)"
	else
		echo "SKIP $1: file system changed between reads; run again"
	fi
}
echo "== data: DMA vs PIO"
set -- $(hashes $RAW $MB); cmp4 "$RAW $MB MiB" "$@"
set -- $(hashes $ESP 64); cmp4 "$ESP" "$@"

echo "== write/readback in /home"
F=/home/emmc-test.tmp
b "mount | grep -q ' /home '" || { bad "/home not mounted, no write test"; F=; }
if [ -n "$F" ]; then
	b "emmcctl dma >/dev/null"
	b "dd if=$RAW of=/tmp/src bs=1m count=32 2>/dev/null && rm -f $F"
	want=$(v "hassh64 </tmp/src")
	b "cp /tmp/src $F && sync" 600 || bad "write $F"
	# drop /home's cached blocks so the readback really reads the disk
	if b "umount /home && mount /home"; then fresh=1; else
		echo "note: /home busy, readback may come from the cache"; fresh=0
	fi
	got=$(v "hassh64 <$F")
	[ "$got" = "$want" ] && ok "DMA write, DMA readback" ||
	    bad "DMA write, DMA readback ($got, want $want)"
	b "emmcctl pio >/dev/null"
	[ $fresh = 1 ] && b "umount /home && mount /home"
	got=$(v "hassh64 <$F")
	[ "$got" = "$want" ] && ok "DMA write, PIO readback" ||
	    bad "DMA write, PIO readback ($got, want $want)"
	b "rm -f $F /tmp/src; sync"
	b "emmcctl dma >/dev/null"
fi

echo "== injected DMA error -> PIO fallback"
want=$(v "emmcctl pio >/dev/null; dd if=$ESP bs=1m count=8 2>/dev/null | hassh64")
b "emmcctl dma >/dev/null && emmcctl inject >/dev/null"
got=$(v "dd if=$ESP bs=1m count=8 2>/dev/null | hassh64")
[ "$got" = "$want" ] && ok "read after injected error correct" ||
    bad "read after injected error ($got, want $want)"
v "emmcctl stat" | tee /dev/stderr | grep -q "dma_dead=1" &&
    ok "DMA off after the error" || bad "DMA still on after the error"

echo "== kernel messages"
b "dmesg | grep -E 'sdhc|smmu' | tail -20"
[ $fails = 0 ] && echo "emmc-test: all passed (reboot to get DMA back)" ||
    { echo "emmc-test: $fails failed"; exit 1; }
