#!/bin/sh
# DHCP at boot (etc/rc: dhcpleased + resolvd) under QEMU, both ways:
#  1. user networking: lease 10.0.2.15 from slirp (10.0.2.2), default
#     route, nameserver 10.0.2.3 in /etc/resolv.conf, ping, bpf via tcpdump
#  2. a NIC on a dead UDP socket (no DHCP server): rc's fallback address
#  3. a relayed server (tests/net/dhcprelay.py) that answers only after
#     rc gave up: rc's ecm0 fallback (address, default route, name
#     server) applied to vio0, then the late lease (unicast offer/ack from
#     the relay, broadcast flag unset) takes over, and the renewal goes
#     unicast to the off-link server through the gateway
# usage: tests/net/qemu-dhcp-test.sh [workdir]
cd "$(dirname "$0")/../.."
w=${1:-/tmp/unoq-dhcptest}; mkdir -p "$w"
fail=0
check() {	# file pattern what
	if grep -q "$2" "$1"; then echo "PASS $3"; else echo "FAIL $3"; fail=1; fi
}
NET=user tools/qemu-run.sh 60 tests/net/guest-dhcp.txt > "$w/lease.log" 2>&1
check "$w/lease.log" 'adding 10.0.2.15 to vio0 (lease from 10.0.2.2)' "dhcpleased lease"
check "$w/lease.log" '^default  *10.0.2.2  *UGS' "default route via 10.0.2.2"
check "$w/lease.log" '^nameserver 10.0.2.3 # resolvd: vio0' "resolv.conf by resolvd"
check "$w/lease.log" '^vio0 \[Bound\]' "dhcpleasectl Bound"
check "$w/lease.log" '3 packets transmitted, 3 packets received' "ping 10.0.2.2"
check "$w/lease.log" '10.0.2.2 > 10.0.2.15: icmp: echo reply' "tcpdump (bpf) sees the reply"
QEMU_EXTRA="-netdev dgram,id=n0,local.type=inet,local.host=127.0.0.1,local.port=17777,remote.type=inet,remote.host=127.0.0.1,remote.port=17778 -device virtio-net-device,netdev=n0" \
    tools/qemu-run.sh 60 tests/net/guest-dhcp.txt > "$w/nolease.log" 2>&1
check "$w/nolease.log" 'rc: no DHCP lease on vio0, using 10.0.2.15/24' "fallback message"
check "$w/nolease.log" 'inet 10.0.2.15 netmask 0xffffff00' "fallback address"
check "$w/nolease.log" '^vio0 \[\(Init\|Selecting\|Requesting\)\]' "dhcpleased still trying"
python3 tests/net/dhcprelay.py 17782 17781 --delay 15 --lease 40 \
    --run 150 > "$w/relay-host.log" 2>&1 &
hp=$!
sleep 1
QEMU_EXTRA="-netdev dgram,id=n0,local.type=inet,local.host=127.0.0.1,local.port=17781,remote.type=inet,remote.host=127.0.0.1,remote.port=17782 -device virtio-net-device,netdev=n0" \
    tools/qemu-run.sh 130 tests/net/guest-dhcp-relay.txt > "$w/relay.log" 2>&1
kill $hp 2>/dev/null
check "$w/relay.log" '^default  *10.0.0.1  *UGS .*  48 vio0' "fallback default route"
check "$w/relay.log" '^nameserver 10.0.0.1 # rc: fallback vio0' "fallback name server"
check "$w/relay-host.log" 'DISCOVER broadcast, .*broadcast flag unset' "client leaves broadcast flag unset"
check "$w/relay-host.log" 'sent ACK unicast to 10.0.0.50 via relay' "relayed unicast offer/ack"
check "$w/relay.log" 'adding 10.0.0.50 to vio0 (lease from 192.168.0.1)' "late lease taken"
check "$w/relay.log" '^default  *10.0.0.1  *UGS .*   8 vio0' "lease's default route preferred"
check "$w/relay.log" '^nameserver 10.0.0.1 # resolvd: vio0' "resolvd name server"
check "$w/relay-host.log" 'REQUEST unicast to 192.168.0.1, ciaddr 10.0.0.50' "renewal to the off-link server"
check "$w/relay.log" 'lease from 192.168.0.1' "lease from the relayed server"
exit $fail
