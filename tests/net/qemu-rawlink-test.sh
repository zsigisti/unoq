#!/bin/sh
# rawlink under QEMU user networking, both directions:
#   host -> guest: host rawlink send -> hostfwd udp -> guest recv
#   guest -> host: guest rawlink send -> slirp 10.0.2.2 -> host recv
# The C binary on both ends; per-chunk + whole-file hassh64 is verified
# by the DONE handshake itself (status 0 = verified ok).
# usage: tests/net/qemu-rawlink-test.sh [workdir] [MiB]
# Ports default to 17102/17002 so parallel QEMU tests don't collide.
cd "$(dirname "$0")/../.."
w=${1:-/tmp/unoq-rawlink}; mb=${2:-64}
HFP=${HFP:-17102}	# host port forwarded to the guest's recv port
GPORT=${GPORT:-7102}	# guest recv port (inside the guest, no conflict)
HPORT=${HPORT:-17002}	# host recv port the guest sends to via 10.0.2.2
mkdir -p "$w"
fail=0
check() { # file pattern what
	if grep -q "$2" "$1"; then echo "PASS $3"; else echo "FAIL $3"; fail=1; fi
}

# host binary (native build of the same source)
cc -O2 -Wall -o "$w/rawlink-host" tests/net/rawlink.c || exit 1

# guest input: listen, wait for the host send, then send back
cat > "$w/guest-input.txt" <<EOF
ifconfig vio0 | grep inet
route -n show -inet | grep default
/usr/tests/net/rawlink recv -t 90 -o /tmp/rl-in $GPORT &
sleep 1
echo RAWLINK-GUEST-RECV-READY
sleep 50
/usr/tests/net/rawlink send -n $mb 10.0.2.2 $HPORT
echo RAWLINK-GUEST-SEND-RC=\$?
sleep 3
hassh64 -f /tmp/rl-in
echo RAWLINK-DONE
poweroff -f
EOF

# host receiver for the guest->host phase; waits from t=0
"$w/rawlink-host" recv -t 0 -o "$w/from-guest" "$HPORT" > "$w/host-recv.log" 2>&1 &
hp=$!

# boot; the guest script sleeps 45 s in recv mode for the host send
NET=user HOSTFWD="udp:127.0.0.1:$HFP-:$GPORT" \
    tools/qemu-run.sh 150 "$w/guest-input.txt" > "$w/guest.log" 2>&1 &
qp=$!

# wait for the guest to announce its receiver, then send host->guest
for i in $(seq 1 90); do
	grep -q RAWLINK-GUEST-RECV-READY "$w/guest.log" 2>/dev/null && break
	sleep 1
done
"$w/rawlink-host" send -n "$mb" 127.0.0.1 "$HFP" > "$w/host-send.log" 2>&1
hs=$?

wait $qp
kill $hp 2>/dev/null
wait $hp 2>/dev/null

echo "--- host send (host->guest) ---"; cat "$w/host-send.log"
echo "--- guest log ---"; grep -E 'rawlink|RAWLINK' "$w/guest.log"
echo "--- host recv (guest->host) ---"; cat "$w/host-recv.log"

check "$w/host-send.log" "receiver verified ok" "host->guest DONE verified"
check "$w/guest.log" "receiver verified ok" "guest->host DONE verified"
check "$w/host-recv.log" "recv: .*MB/s" "host recv completed"
check "$w/guest.log" "RAWLINK-GUEST-SEND-RC=0" "guest send exit 0"
exit $fail
