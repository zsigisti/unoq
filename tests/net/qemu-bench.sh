# virtio-net throughput bench: ping smoke test, then tcpbench both ways
# through QEMU user networking.  Host side: tests/net/hostside.py (sink
# on 7001, big-file sender to guest 7101 triggered by the ready-tcp UDP).
# usage: tests/net/qemu-bench.sh [workdir] [MiB] [qemu-seconds]
cd "$(dirname "$0")/../.."
w=${1:-/tmp/unoq-bench}; mb=${2:-100}; secs=${3:-120}
mkdir -p "$w"
PATTERN=${PATTERN:-1} python3 tests/net/hostside.py "$w" "$mb" 400 > "$w/host.log" 2>&1 &
hp=$!
trap 'kill $hp 2>/dev/null' EXIT
sleep 3
cat > "$w/guest.txt" <<EOF
sleep 15
ping -c 3 10.0.2.2
/usr/tests/net/tcpbench send 10.0.2.2 7001 $mb
(sleep 1; echo ready-tcp | nc -u -w1 10.0.2.2 7002) & /usr/tests/net/tcpbench recv 7101 $mb
echo BENCH-DONE
reboot
EOF
# qemu-run.sh's input pipeline sleeps the full $secs even after the guest
# reboots, so run it in the background and stop as soon as BENCH-DONE
# shows up; a lingering hostside.py would hold ports 7001/7002 and feed
# the *next* run's guest.
NET=user HOSTFWD="tcp:127.0.0.1:7101-:7101,udp:127.0.0.1:7102-:7102" \
    tools/qemu-run.sh "$secs" "$w/guest.txt" > "$w/guest.log" 2>&1 &
qp=$!
for i in $(seq 1 "$secs"); do
	grep -q BENCH-DONE "$w/guest.log" 2>/dev/null && break
	kill -0 $qp 2>/dev/null || break
	sleep 1
done
sleep 8			# guest reboot -> -no-reboot exits qemu
kill $qp $hp 2>/dev/null
pkill -f "qemu-system-aarch64" 2>/dev/null
wait $qp 2>/dev/null
echo "=== guest ==="; cat "$w/guest.log"
echo "=== host ==="; cat "$w/host.log"
