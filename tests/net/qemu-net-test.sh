#!/bin/sh
# Guest<->host network test under QEMU user networking (needs a built
# kernel with the ramdisk): ping, UDP and TCP both ways with nc, a
# 100 MiB TCP transfer each way checked by sha256, netstat/route.
# usage: tests/net/qemu-net-test.sh [workdir] [MiB]
# Exit status 0 only if everything arrived whole (netcheck.py).
cd "$(dirname "$0")/../.."
w=${1:-/tmp/unoq-nettest}; mb=${2:-100}
mkdir -p "$w"
w=$(cd "$w" && pwd)
truncate -s 64M "$w/disk.img"	# its own: other QEMUs may be running
python3 tests/net/hostside.py "$w" "$mb" 400 > "$w/host.log" 2>&1 &
hp=$!
sleep 3
DISK="$w/disk.img" NET=user HOSTFWD="tcp:127.0.0.1:7101-:7101,udp:127.0.0.1:7102-:7102" \
    tools/qemu-run.sh 300 tests/net/guest-net.txt > "$w/guest.log" 2>&1
kill $hp 2>/dev/null
cat "$w/host.log"
exec python3 tests/net/netcheck.py "$w"
