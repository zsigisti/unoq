#!/bin/sh
# Kernel leak soak in QEMU (docs/leak-audit.md): boots the image, runs
# leaksoak (tests/leak/leaksoak.c) and names the call sites of anything
# that grew, from obj/$PROFILE/kernel.elf.
#
# usage: tests/leak/qemu-leak.sh [leaksoak args...]
#   e.g. tests/leak/qemu-leak.sh -n 500 fork_exit pipe
#   LEAK_FFS=1  also soak the file workloads on a fresh FFS (newfs on
#               the QEMU disk, obj/disk.img: its contents are lost);
#               LEAK_FFS_N sets its iterations (default "-n 200")
#   LEAK_SECS   QEMU time limit (default 1800)
# Exit status: 0 all PASS, 1 a workload leaked or the run broke.
cd "$(dirname "$0")/../.."
P=${PROFILE:-base}
log=$(mktemp /tmp/qemu-leak.XXXXXX)
in=$(mktemp /tmp/qemu-leak-in.XXXXXX)
trap 'rm -f $in' EXIT
{
	echo "leaksoak $*; echo leaksoak-exit=\$?"
	if [ -n "$LEAK_FFS" ]; then
		echo "newfs -q /dev/rvd0c >/dev/null && mkdir -p /mnt/ffs &&" \
		    "mount /dev/vd0c /mnt/ffs && leaksoak -d /mnt/ffs ${LEAK_FFS_N:--n 200} file" \
		    "unlinked_open unlinked_mmap dirops fifo locks mmap ktrace create_keep;" \
		    "echo leaksoak-ffs-exit=\$?; umount /mnt/ffs"
	fi
	echo "echo leak""soak-done"
} > $in
# like tools/qemu-run.sh, but stops QEMU as soon as the soak is done
O=obj/$P
( w=0
  until grep -q ':~# ' $log 2>/dev/null || [ $w -ge 120 ]; do
	sleep 1; w=$((w + 1)); done
  sleep 1; cat $in; exec sleep ${LEAK_SECS:-1800} ) |
  timeout ${LEAK_SECS:-1800} qemu-system-aarch64 -M virt,gic-version=3,acpi=off \
  -cpu cortex-a53 -smp 4 -m 2G -bios /usr/share/edk2/aarch64/QEMU_EFI.fd \
  -nographic -no-reboot -drive format=raw,file=fat:$O/esp,readonly=on \
  -serial mon:stdio -global virtio-mmio.force-legacy=false \
  -drive if=none,id=d0,format=raw,file=obj/disk.img \
  -device virtio-blk-device,drive=d0 > $log 2>&1 &
qpid=$!	# timeout(1), the pipeline's last command
w=0
while kill -0 $qpid 2>/dev/null && [ $w -lt ${LEAK_SECS:-1800} ]; do
	grep -aq '^leaksoak-done' $log && break
	sleep 2; w=$((w + 2))
done
kill $qpid 2>/dev/null		# timeout passes it on to QEMU
wait $qpid 2>/dev/null
pkill -P $$ sleep 2>/dev/null	# the input feeder
tr -d '\r' < $log > $log.txt && mv $log.txt $log
grep -a -E '^(PASS|LEAK|  site|  pool|  pages|leaksoak)' $log |
while IFS= read -r l; do
	case "$l" in
	"  site "*)
		a=$(echo "$l" | awk '{print $2}')
		s=$(llvm-symbolizer --obj=obj/$P/kernel.elf --functions=short \
		    --relativenames $(printf '0x%x' $((a - 4))) | head -2 |
		    tr '\n' ' ')
		echo "$l  $s" ;;
	*)	echo "$l" ;;
	esac
done
echo "log: $log"
grep -aq 'leaksoak-exit=0' $log || exit 1
[ -z "$LEAK_FFS" ] || grep -aq 'leaksoak-ffs-exit=0' $log || exit 1
exit 0
