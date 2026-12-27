#!/bin/sh
# Exercise the SDHCI core (sys/dev/sdmmc/sdhc.c) under QEMU: sdhci-pci +
# emmc model on a sparse 4 GiB scratch image (sector addressed, like the
# board), boot option sdhctest.  Checks DMA vs PIO reads, DMA writes
# (host-side, against the image file), the DMA error -> PIO fallback for
# reads and writes, the failed-self-check path, emmc=pio, 32- and 64-bit
# ADMA2, and that plain boots (selftest) are unaffected.
#   usage: tests/emmc/qemu-emmc.sh   (after make; needs emmcctl in the ramdisk)
cd "$(dirname "$0")/../.."
T=${TMPDIR:-/tmp}/emmc-qemu.$$
mkdir -p $T
CMDLINE=obj/${PROFILE:-base}/esp/cmdline.txt
saved=$(cat $CMDLINE 2>/dev/null)
trap 'printf "%s\n" "$saved" > $CMDLINE; rm -rf $T' EXIT
fails=0
pass() { echo "PASS $*"; }
fail() { echo "FAIL $*"; fails=$((fails + 1)); }

mkimg() {
	rm -f $T/emmc.img
	truncate -s 4G $T/emmc.img
	for at in 0 2046 4092; do
		dd if=/dev/urandom of=$T/emmc.img bs=1M count=$([ $at = 0 ] && echo 64 || echo 4) \
		    seek=$at conv=notrunc status=none
	done
	cp --sparse=always $T/emmc.img $T/orig.img
}

# boot <name> <cmdline> <sdhci-pci options> <guest input file>
boot() {
	printf "%s\n" "$2" > $CMDLINE
	QEMU_EXTRA="-device sdhci-pci$3 -drive if=none,id=e0,format=raw,file=$T/emmc.img -device emmc,drive=e0" \
	    tools/qemu-run.sh ${SECS:-60} $4 > $T/$1.log 2>&1
}

has() { grep -q -- "$2" $T/$1.log && pass "$1: $3" || fail "$1: $3 (no '$2')"; }

# image == orig except the listed byte ranges, which must hold orig[0:len]
# imgcheck <name> "<off> <len>" ...
imgcheck() {
	n=$1; shift
	python3 - $T/orig.img $T/emmc.img "$@" <<'PY' && pass "$n: image contents" || fail "$n: image contents"
import sys
orig, img = open(sys.argv[1], 'rb'), open(sys.argv[2], 'rb')
regs = [tuple(map(int, a.split())) for a in sys.argv[3:]]
src = orig.read(max([l for _, l in regs] + [0])); orig.seek(0)
ok = True
for off, l in regs:
    img.seek(off)
    if img.read(l) != src[:l]:
        print("  region %d+%d not written as expected" % (off, l)); ok = False
pos, C = 0, 1 << 22
while True:
    a, b = orig.read(C), img.read(C) if img.seek(pos) is not None else b''
    if not a: break
    if a != b:
        for i in range(0, len(a), 512):
            o = pos + i
            if a[i:i+512] != b[i:i+512] and not any(r <= o < r + l for r, l in regs):
                print("  unexpected change at byte %d" % o); ok = False; break
    pos += len(a)
sys.exit(0 if ok else 1)
PY
}

MB=1048576
cat > $T/main.in <<'EOF2'
D=/dev/rsd0c
emmcctl -f $D stat | head -1
dd if=$D of=/tmp/a bs=64k count=64 2>/dev/null
emmcctl -f $D pio >/dev/null
dd if=$D of=/tmp/b bs=64k count=64 2>/dev/null
cmp /tmp/a /tmp/b && echo "R1 dma-read-equals-pio"
emmcctl -f $D dma >/dev/null
ok=1; for n in 131072 1048576 4194304; do dd if=$D of=/tmp/c bs=$n count=$((4194304 / n)) 2>/dev/null; cmp /tmp/a /tmp/c || ok=0; done; [ $ok = 1 ] && echo "R1 large-raw-reads"
emmcctl -f $D dma >/dev/null
dd if=/dev/sd0c of=/tmp/d bs=64k count=64 2>/dev/null
cmp /tmp/a /tmp/d && echo "R2 block-device-read-equal"
dd if=/tmp/a of=$D bs=64k seek=256 2>/dev/null
dd if=/tmp/a of=$D bs=512 count=1 seek=65536 2>/dev/null
dd if=/tmp/a of=$D bs=1536 count=1 seek=22000 2>/dev/null
dd if=$D of=/tmp/c bs=64k skip=256 count=64 2>/dev/null
cmp /tmp/a /tmp/c && echo "W1 dma-write-readback"
emmcctl -f $D stat
emmcctl -f $D inject >/dev/null
dd if=$D of=/tmp/e bs=64k count=64 2>/dev/null
cmp /tmp/a /tmp/e && echo "F1 read-after-injected-error-equal"
dd if=/tmp/a of=$D bs=64k seek=1024 2>/dev/null
emmcctl -f $D stat
emmcctl -f $D dma || echo "F2 dma-stays-off"
dmesg | grep -E '\] sdhctest'
echo ALL-DONE; reboot
EOF2

for cfg in "32::" "64:,sd-spec-version=3,capareg=0x157834b4:,verify"; do
	bits=${cfg%%:*}; rest=${cfg#*:}; dev=${rest%%:*}; opt=${rest#*:}
	n=adma$bits
	mkimg
	boot $n "sdhctest emmc=rw$opt" "$dev" $T/main.in
	has $n "ADMA2 $bits-bit" "ADMA2 $bits-bit selected"
	has $n "DMA self-check passed" "self-check passed"
	has $n "^R1 dma-read-equals-pio" "DMA read == PIO read (4 MiB raw)"
	has $n "^R1 large-raw-reads" "the same in pieces of 128 KiB to 4 MiB"
	has $n "^R2 block-device" "block device (buffer cache) read via DMA"
	has $n "^W1 dma-write-readback" "DMA writes read back"
	has $n "dma_errors=0 verified=[1-9]" "DMA writes verified by PIO readback"
	has $n "injecting a DMA error" "error injected"
	has $n "retrying by PIO" "PIO retry after DMA error"
	has $n "^F1 read-after" "read after injected error correct"
	has $n "mode=pio dma_ok=1 dma_dead=1" "DMA off for good"
	has $n "^F2 dma-stays-off" "DMA cannot be re-enabled"
	has $n "^ALL-DONE" "script finished"
	imgcheck $n "$((16 * MB)) $((4 * MB))" "$((32 * MB)) 512" \
	    "$((22000 * 1536)) 1536" "$((64 * MB)) $((4 * MB))"
done
grep -q "verify_left=-1" $T/adma64.log && pass "adma64: emmc=verify verifies all" ||
    fail "adma64: emmc=verify verifies all"

# a DMA write that fails: PIO rewrite, data must still land
cat > $T/winj.in <<'EOF2'
dd if=/dev/rsd0c of=/tmp/a bs=64k count=4 2>/dev/null
emmcctl -f /dev/rsd0c inject >/dev/null
dd if=/tmp/a of=/dev/rsd0c bs=64k seek=512 2>/dev/null
emmcctl -f /dev/rsd0c stat | head -1
echo ALL-DONE; reboot
EOF2
mkimg
boot winj "sdhctest emmc=rw" "" $T/winj.in
has winj "DMA write of .* failed" "DMA write error reported"
has winj "mode=pio dma_ok=1 dma_dead=1" "DMA off after write error"
imgcheck winj "$((32 * MB)) $((256 * 1024))"

# self-check failure keeps PIO; reads still right
cat > $T/ro.in <<'EOF2'
emmcctl -f /dev/rsd0c stat
dd if=/dev/rsd0c bs=64k count=64 2>/dev/null | hassh64
echo ALL-DONE; reboot
EOF2
mkimg
want=$(head -c $((4 * MB)) $T/orig.img > $T/h && obj/host/hassh64 -f $T/h | cut -d' ' -f1)
boot failcheck "sdhctest emmc=failcheck" "" $T/ro.in
has failcheck "PIO (self-check: data differs" "failed self-check -> PIO"
has failcheck "mode=pio dma_ok=0" "PIO mode reported"
has failcheck "$want" "PIO read correct"
has failcheck "dma_rd=[1-9]" "self-check used DMA"
boot pio "sdhctest emmc=pio" "" $T/ro.in
has pio "PIO (emmc=pio)" "emmc=pio honoured"
has pio "dma_rd=0 " "no DMA command issued"
has pio "$want" "PIO read correct"
imgcheck pio

# plain boot: no sdhc, selftest unaffected
printf "%s\n" "selftest" > $CMDLINE
SECS=40 tools/qemu-run.sh 40 /dev/null > $T/plain.log 2>&1
has plain "selftest: 25 passed, 0 failed" "selftest 25/25"
grep -q "sdhc" $T/plain.log && fail "plain: sdhc lines in a normal boot" ||
    pass "plain: no sdhc in a normal boot"

[ $fails = 0 ] && echo "emmc-qemu: all passed" || { echo "emmc-qemu: $fails failed (logs in $T)"; trap - EXIT; printf "%s\n" "$saved" > $CMDLINE; exit 1; }
