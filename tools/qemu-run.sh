#!/bin/sh
# Boot the image in QEMU with scripted console input; output to stdout.
# usage: tools/qemu-run.sh <seconds> [input-file]
# QEMU_EXTRA: more qemu arguments (e.g. test devices); PROFILE: which build
secs=${1:-20}; input=${2:-/dev/null}
cd "$(dirname "$0")/.."
P=${PROFILE:-base}; O=obj/$P
# NET=user: a virtio-net NIC on QEMU's user-mode network (guest 10.0.2.15,
# gateway 10.0.2.2); HOSTFWD="tcp::5555-:5555,udp::5556-:5556" forwards ports
netargs=
if [ "$NET" = user ]; then
	fwd=
	for f in $(echo "$HOSTFWD" | tr ',' ' '); do fwd="$fwd,hostfwd=$f"; done
	netargs="-netdev user,id=n0$fwd -device virtio-net-device,netdev=n0"
fi
( sleep ${QEMU_INPUT_DELAY:-6}; cat "$input"; sleep "$secs" ) | timeout "$secs" \
  qemu-system-aarch64 -M virt,gic-version=3,acpi=off -cpu cortex-a53 -smp 4 \
  -m 2G -bios /usr/share/edk2/aarch64/QEMU_EFI.fd -nographic -no-reboot \
  -drive format=raw,file=fat:$O/esp,readonly=on -serial mon:stdio \
  -global virtio-mmio.force-legacy=false \
  -drive if=none,id=d0,format=raw,file=obj/disk.img \
  -device virtio-blk-device,drive=d0 $netargs $QEMU_EXTRA 2>&1 | tr -d '\r'
