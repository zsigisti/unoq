#!/bin/sh
# Regression in QEMU: the *.txt here, a VM each, at the same time.
#   usage: tests/regress/run.sh [seconds] [mem|swap|fs|ipc ...]   (after build-userland.sh + make)
cd "$(dirname "$0")/../.."; T=${1:-240}; [ $# -gt 0 ] && shift; P=${*:-mem swap fs ipc}; W=obj/regress; rc=0
# disk images on a real disk: /tmp may be RAM, and several VMs plus their disks
# in RAM have run a 16 GB host out of memory
free=$(awk '/MemAvailable/ {print int($2 / 1024)}' /proc/meminfo)
[ "$free" -gt 4500 ] || { echo "regress: only $free MiB of memory free, not starting" >&2; exit 2; }
mkdir -p $W; rm -f $W/*.img $W/*.log $W/*.sum
for p in $P; do
	truncate -s 3G $W/$p.img
	(QEMU_EXTRA="-m 512M" DISK=$W/$p.img timeout $((T + 5)) tools/qemu-run.sh $T tests/regress/$p.txt > $W/$p.log 2>&1) &
done
wait
for p in $P; do
	echo "== $p"
	# the console echoes each command, sometimes before the prompt: keep only
	# what the tests printed
	tr -d '\r' < $W/$p.log | grep -a -v 'unoq:[^ ]*#\|LOGIN FAILURE\|BdsDxe\|checking on\|^cmdline:\|| grep\|echo ["'\'']*\(PASS\|FAIL\)' |
	    grep -a -E '^PASS|FAIL|PASS|passed|failed|panic|KASSERT|witness|lock order|stall|hang: |UNREF|INCORRECT|files,|^ALLDONE|not found|^(Segmentation fault|Bus error|Illegal instruction|Abort trap)' |
	    tee $W/$p.sum | grep -a -v '^PASS '
	grep -q '^ALLDONE' $W/$p.sum || { echo "BAD $p: did not finish"; rc=1; }
	grep -E 'FAIL|[1-9][0-9]* failed|panic|KASSERT|witness|lock order|stall|hang: |UNREF|INCORRECT|not found|^(Segmentation fault|Bus error|Illegal instruction|Abort trap)' $W/$p.sum && rc=1
	echo "$(grep -c '^PASS ' $W/$p.sum) PASS lines"
done
rm -f $W/*.img; [ $rc = 0 ] && echo "regress: OK" || echo "regress: PROBLEMS (logs in $W)"; exit $rc
