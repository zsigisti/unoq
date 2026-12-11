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
# NET=user / HOSTFWD like tools/qemu-run.sh: guest 10.0.2.15 behind QEMU
# user networking; each hostfwd spec is forwarded to the same guest port.
netargs=
if [ "$NET" = user ]; then
	fwd=
	for f in $(echo "$HOSTFWD" | tr ',' ' '); do fwd="$fwd,hostfwd=$f"; done
	netargs="-netdev user,id=n0$fwd -device virtio-net-device,netdev=n0"
fi
# input starts once the shell prompt shows up (INJECT_DELAY=<s> forces a
# fixed delay instead; the wait is capped at QEMU_BOOT_MAX, default 90 s)
log=$(mktemp /tmp/qemu-inject.XXXXXX); trap 'rm -f $B64 $log' EXIT
( if [ -n "$INJECT_DELAY" ]; then sleep "$INJECT_DELAY"
  else
	w=0
	until grep -q ':~# ' $log 2>/dev/null || [ $w -ge ${QEMU_BOOT_MAX:-90} ]
	do sleep 1; w=$((w + 1)); done
	sleep 1
  fi
  printf 'stty -echo\n'
  printf 'b64decode -o %s.gz\nbegin-base64 644 x\n' "$GUEST"
  python3 - "$B64" <<'PY'
import sys, time
data = open(sys.argv[1]).read()
# the guest tty drops bytes when we outrun it: small chunks, and a pause
# between them (INJECT_CHUNK/INJECT_DELAY_MS tune the rate)
chunk = int(__import__('os').environ.get('INJECT_CHUNK', '384'))
pause = float(__import__('os').environ.get('INJECT_DELAY_MS', '60')) / 1000
for i in range(0, len(data), chunk):
    sys.stdout.write(data[i:i+chunk]); sys.stdout.flush()
    time.sleep(pause)
PY
  printf '====\nstty echo\ngunzip -f %s.gz\nchmod +x %s\n' "$GUEST" "$GUEST"
  [ -n "$EXTRA" ] && printf '%s\n' "$EXTRA"
  sleep "$SECS" ) | timeout $((SECS + 50)) \
  qemu-system-aarch64 -M virt,gic-version=3,acpi=off -cpu cortex-a53 -smp ${SMP:-4} \
  -m ${MEM:-2G} -bios /usr/share/edk2/aarch64/QEMU_EFI.fd -nographic -no-reboot \
  -drive format=raw,file=fat:obj/base/esp,readonly=on -serial mon:stdio \
  -global virtio-mmio.force-legacy=false \
  -drive if=none,id=d0,format=raw,file=obj/disk.img \
  -device virtio-blk-device,drive=d0 $netargs 2>&1 |
  stdbuf -o0 tr -d '\r' | tee $log
