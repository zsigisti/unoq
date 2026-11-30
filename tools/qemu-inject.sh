#!/bin/sh
# Boot QEMU and inject a gzipped binary as base64 over the serial console.
# usage: tools/qemu-inject.sh <binary> <guest-path> <seconds> [extra-input]
# The binary is xcc-built for unoq; it lands at <guest-path> chmod +x.
set -e
cd "$(dirname "$0")/.."
BIN=$1; GUEST=$2; SECS=${3:-40}; EXTRA=${4:-}
B64=/tmp/qemu-inject.$$.b64
python3 - "$BIN" "$B64" <<'PY'
import base64, gzip, sys
open(sys.argv[2], 'w').write(base64.encodebytes(
    gzip.compress(open(sys.argv[1], 'rb').read(), 9)).decode())
PY
trap 'rm -f $B64' EXIT
( sleep 6
  printf 'stty -echo\n'
  printf 'b64decode -o %s.gz\nbegin-base64 644 x\n' "$GUEST"
  python3 - "$B64" <<'PY'
import sys, time
data = open(sys.argv[1]).read()
for i in range(0, len(data), 512):
    sys.stdout.write(data[i:i+512]); sys.stdout.flush()
    time.sleep(0.02)
PY
  printf '====\nstty echo\ngunzip -f %s.gz\nchmod +x %s\n' "$GUEST" "$GUEST"
  [ -n "$EXTRA" ] && printf '%s\n' "$EXTRA"
  sleep "$SECS" ) | timeout $((SECS + 50)) \
  qemu-system-aarch64 -M virt,gic-version=3,acpi=off -cpu cortex-a53 -smp ${SMP:-4} \
  -m ${MEM:-2G} -bios /usr/share/edk2/aarch64/QEMU_EFI.fd -nographic -no-reboot \
  -drive format=raw,file=fat:obj/base/esp,readonly=on -serial mon:stdio \
  -global virtio-mmio.force-legacy=false \
  -drive if=none,id=d0,format=raw,file=obj/disk.img \
  -device virtio-blk-device,drive=d0 2>&1 | tr -d '\r'
