#!/bin/sh
# Boot the image in QEMU with scripted console input; output to stdout.
# usage: tools/qemu-run.sh <seconds> [input-file]
# QEMU_EXTRA: more qemu arguments (e.g. test devices)
secs=${1:-20}; input=${2:-/dev/null}
cd "$(dirname "$0")/.."
( sleep ${QEMU_INPUT_DELAY:-6}; cat "$input"; sleep "$secs" ) | timeout "$secs" \
  qemu-system-aarch64 -M virt,gic-version=3,acpi=off -cpu cortex-a53 -smp 4 \
  -m 2G -bios /usr/share/edk2/aarch64/QEMU_EFI.fd -nographic -no-reboot \
  -drive format=raw,file=fat:obj/esp,readonly=on -serial mon:stdio \
  -global virtio-mmio.force-legacy=false \
  -drive if=none,id=d0,format=raw,file=obj/disk.img \
  -device virtio-blk-device,drive=d0 $QEMU_EXTRA 2>&1 | tr -d '\r'
