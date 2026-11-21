#!/bin/sh
# Two QEMU guests running the relay profile: one is the relay, one plays
# the fracture edge.  They share a point-to-point link (10.9.0.0/24, the
# "internet" between them); the relay's other NIC is QEMU user networking
# with the host at 203.0.113.2, a public-looking address, as the exit.
#
# The edge guest boots the same image with pf turned off.
# Checks: the WireGuard tunnel comes up, ping and a hashed TCP transfer
# through it, the edge's traffic leaves NATed through the relay's
# uplink, and pf refuses the edge everything private or local.
# usage: tests/relay/qemu-relay-test.sh [workdir]   (after building relay)
cd "$(dirname "$0")/../.."
w=${1:-/tmp/unoq-relaytest}; mkdir -p "$w"
O=obj/relay
[ -f $O/esp/EFI/BOOT/BOOTAA64.EFI ] || { echo "build the relay profile first"; exit 1; }
rpriv=$(wg genkey); rpub=$(echo $rpriv | wg pubkey)
epriv=$(wg genkey); epub=$(echo $epriv | wg pubkey)
mb=16

cat > $w/relay.in <<EOT
ifconfig vio1 inet 10.9.0.2/24 up
umask 077; printf 'wgkey $rpriv\nwgpeer $epub wgendpoint 10.9.0.1 51822 wgaip 10.50.0.1/32 wgpka 25\ninet 10.50.0.2/24\n' > /etc/hostname.wg0; umask 022
relayctl up
sleep 12
echo "== relay show"; relayctl show
nc -l 10.50.0.2 7302 > /dev/null &
sleep 40
echo "== relay show2"; relayctl show
echo "== pf states"; pfctl -ss
echo "== pf rules"; pfctl -vsr | grep -A1 'block' | head -20
EOT

cat > $w/edge.in <<EOT
pfctl -qd
ifconfig vio0 inet 10.9.0.1/24 up
ifconfig wg0 create wgkey $epriv wgport 51822 wgpeer $rpub wgaip 0.0.0.0/0
ifconfig wg0 inet 10.50.0.1/24 up
route -q add 203.0.113.0/24 10.50.0.1
route -q add 192.168.77.0/24 10.50.0.1
sleep 6
echo "== edge ping"; ping -c 3 -w 2 10.50.0.2 | tail -2
echo "== edge exit"; dd if=/dev/urandom bs=1m count=$mb 2>/dev/null > /tmp/d; sha256 -q /tmp/d
nc -N -w 10 203.0.113.2 7301 < /tmp/d; echo "exit nc: \$?"
echo "== edge private"; nc -z -w 3 192.168.77.1 80; echo "private nc: \$?"
echo "== edge self"; nc -z -w 3 10.50.0.2 7302; echo "self nc: \$?"
echo "== edge done"
EOT

# host side of the exit: receive the edge's upload, hash it, note the peer
python3 - "$w" > $w/host.log 2>&1 <<'PY' &
import hashlib, socket, sys
s = socket.socket(); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
s.bind(("127.0.0.1", 7301)); s.listen(1); s.settimeout(240)
c, a = s.accept(); h = hashlib.sha256(); n = 0
while True:
    b = c.recv(65536)
    if not b: break
    h.update(b); n += len(b)
print("host got", n, "bytes sha256", h.hexdigest(), "from", a)
PY
hp=$!

run() {	# run name input netargs...
	n=$1 in=$2; shift 2
	( sleep 14; cat $in; sleep 200 ) | timeout 110 \
	  qemu-system-aarch64 -M virt,gic-version=3,acpi=off -cpu cortex-a53 -smp 2 \
	  -m 1G -bios /usr/share/edk2/aarch64/QEMU_EFI.fd -nographic -no-reboot \
	  -drive format=raw,file=fat:$O/esp,readonly=on -serial mon:stdio \
	  -global virtio-mmio.force-legacy=false "$@" 2>&1 | tr -d '\r' > $w/$n.log
}
link="dgram,local.type=inet,local.host=127.0.0.1,remote.type=inet,remote.host=127.0.0.1"
run edge $w/edge.in \
  -netdev $link,id=l,local.port=7211,remote.port=7212 -device virtio-net-device,netdev=l,mac=52:54:00:00:00:01 &
ep=$!
run relay $w/relay.in \
  -netdev $link,id=l,local.port=7212,remote.port=7211 -device virtio-net-device,netdev=l,mac=52:54:00:00:00:02 \
  -netdev user,id=u,net=203.0.113.0/24,host=203.0.113.2 -device virtio-net-device,netdev=u,mac=52:54:00:00:00:03
wait $ep; kill $hp 2>/dev/null

sent=$(grep -A2 '^== edge exit' $w/edge.log | grep -Eo '^[0-9a-f]{64}$')
pass=0 fail=0
check() { if eval "$2"; then pass=$((pass+1)); echo "PASS $1"; else fail=$((fail+1)); echo "FAIL $1"; fi; }
check "tunnel handshake" "grep -A12 '== relay show2' $w/relay.log | grep -q 'last handshake'"
check "ping over wg" "grep -A2 '== edge ping' $w/edge.log | grep -q ' 0.0% packet loss'"
check "exit upload hashed" "[ -n '$sent' ] && grep -q '$sent' $w/host.log"
check "exit is NATed by pf" "grep -A20 '== pf states' $w/relay.log | grep -q '(10.50.0.1:[0-9]*) -> 203.0.113.2:7301'"
check "private range refused" "grep -q 'private nc: 1' $w/edge.log"
check "relay itself refused" "grep -q 'self nc: 1' $w/edge.log"
echo "$pass passed, $fail failed (logs in $w)"
[ $fail = 0 ]
