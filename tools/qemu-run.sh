#!/bin/sh
# Boot the image in QEMU with scripted console input; output to stdout.
# usage: tools/qemu-run.sh <seconds> [input-file]
# QEMU_EXTRA: more qemu arguments (e.g. test devices); PROFILE: which build;
# DISK: the virtio disk image (default obj/disk.img; one QEMU per image)
secs=${1:-20}; input=${2:-/dev/null}
cd "$(dirname "$0")/.."
P=${PROFILE:-base}; O=obj/$P
# a fresh checkout has no disk yet: start with a blank (sparse) one
if [ -z "$DISK" ] && [ ! -e obj/disk.img ]; then
	mkdir -p obj && truncate -s 1G obj/disk.img
fi
# NET=user: a virtio-net NIC on QEMU's user-mode network (guest 10.0.2.15,
# gateway 10.0.2.2); HOSTFWD="tcp::5555-:5555,udp::5556-:5556" forwards ports
netargs=
if [ "$NET" = user ]; then
	fwd=
	for f in $(echo "$HOSTFWD" | tr ',' ' '); do fwd="$fwd,hostfwd=$f"; done
	netargs="-netdev user,id=n0$fwd -device virtio-net-device,netdev=n0"
fi
# Input goes in once the shell prompt shows up (a fixed delay lost the
# input whenever boot ran long); QEMU_INPUT_DELAY=<s> forces the old
# fixed delay, QEMU_BOOT_MAX caps the wait (default 90 s).
log=$(mktemp /tmp/qemu-run.XXXXXX); trap 'rm -f $log $log.pid' EXIT
( if [ -n "$QEMU_INPUT_DELAY" ]; then sleep "$QEMU_INPUT_DELAY"
  else
	w=0
	until grep -q ':~# ' $log 2>/dev/null || [ $w -ge ${QEMU_BOOT_MAX:-90} ]
	do sleep 1; w=$((w + 1)); done
	sleep 1
  fi
  cat "$input"
  # keep the console open until QEMU is gone (it ends when the guest reboots)
  while kill -0 "$(cat $log.pid)" 2>/dev/null; do sleep 0.5; done ) |
  sh -c 'echo $$ > "$0"; exec "$@"' $log.pid timeout "$secs" \
  qemu-system-aarch64 -M virt,gic-version=3,acpi=off -cpu cortex-a53 -smp 4 \
  -m 2G -bios /usr/share/edk2/aarch64/QEMU_EFI.fd -nographic -no-reboot \
  -drive format=raw,file=fat:$O/esp,readonly=on -serial mon:stdio \
  -global virtio-mmio.force-legacy=false \
  -drive if=none,id=d0,format=raw,discard=unmap,file=${DISK:-obj/disk.img} \
  -device virtio-blk-device,drive=d0 $netargs $QEMU_EXTRA 2>&1 |
  stdbuf -o0 tr -d '\r' | tee $log
