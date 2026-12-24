#!/bin/sh
# soak.sh DIR HOURS [PC-address]: hours of mixed load on the board, every
# result checked.  One line per step in DIR/log, on the disk, so it is there
# after a reset.  DIR/mem has the free pages after each round, with the caches
# emptied: a leak falls steadily there.  DIR/mem.full has all of kmemstat and
# the size of every program; tools/kmemsym.py names the kernel's call sites.
#
# DIR (on FFS) needs bin/ with the real programs and w.tar.zst and bench.sh
# (tools/realapps); PC-address runs tests/soak/peer.py.  About 1 GB is
# written per round, and a round with its rest takes 4-5 minutes.
# Boot with "mcheck" to have the kernel check its freed memory meanwhile.
D=$1; end=$(($(date +%s) + $2 * 3600)); peer=$3; P=19300
PATH=/bin:/sbin:/usr/bin:/usr/sbin
cd "$D" || exit 1
bad=0 round=0
say() { echo "$(date '+%m-%d %H:%M:%S') $*" >> log; }

# step NAME command...: fails on its exit status or a FAIL/WRONG in the output
step() {
	n=$1; shift; t0=$(date +%s)
	"$@" > out 2>&1; rc=$?
	if [ $rc != 0 ] || grep -q -E 'FAIL|WRONG|LEAK|[1-9][0-9]* failed' out; then
		bad=$((bad + 1)); say "FAIL $n (exit $rc)"; cp out "fail.$round.$n"
	else
		say "ok $n $(($(date +%s) - t0))s"
	fi
}

ask() { { echo "$1"; [ -z "$2" ] || cat "$2"; } | nc -N -w 20 "$peer" $P; }
net() {
	want=$(ask sha) && [ ${#want} = 64 ] || { echo "FAIL no answer from the PC"; return 1; }
	ask get > net.rx; got=$(sha256 -q net.rx)
	[ "$got" = "$want" ] || { echo "FAIL received $got, not $want"; return 1; }
	back=$(ask put net.rx)
	[ "$back" = "$want" ] || { echo "FAIL the PC got $back, not $want"; return 1; }
}
wifi() {		# the same without the cable's network
	ifconfig ecm0 down; sleep 3
	route -n get "$peer" | grep -q 'interface: wcn0' && net; r=$?
	ifconfig ecm0 up; sleep 5
	return $r
}
wifi_again() {		# the modem from the start: it has to come back
	kill -HUP $(ps -axo pid,command | sed -n 's/^ *\([0-9]*\) modemd.*/\1/p')
	sleep 10; i=0
	until ifconfig wcn0 2>/dev/null | grep -q 'status: active' &&
	    ping -c 1 -w 2 "$peer" >/dev/null 2>&1; do
		i=$((i + 1)); [ $i -lt 40 ] || { echo "FAIL no Wi-Fi after 2 min"; return 1; }
		sleep 3
	done
}
apps() { mkdir -p work; "$D/bin/dash" bench.sh "$D/bin" "$D/work" "$D/w.tar.zst" disk; r=$?; cp out apps.last; rm -rf work; mkdir work; return $r; }
kernel() { dmesg | grep -v -e cmdline: -e 'mcheck on' | grep -i -E 'witness:|panic|lock order|KASSERT|stall|malloc: |unaligned|discard failed|dma error' > k; ! [ -s k ] || { cat k; cmp -s k k.seen && return 0; cp k k.seen; echo FAIL new kernel messages; }; }

say "start: $(uname -v), $2 h"
while [ "$(date +%s)" -lt $end ]; do
	round=$((round + 1))
	step apps apps
	mkdir -p t
	step storetest storetest "$D/t" 25 4 48
	step churntest churntest "$D/t" 6 500
	step nameracetest nameracetest "$D/t"
	step unlinkrace unlinkrace "$D/t" 5
	step thrmemtest thrmemtest 8 4
	step forktest forktest
	step smpstress smpstress -s 5
	[ -z "$peer" ] || step net net
	[ -z "$peer" ] || [ $((round % 5)) != 2 ] || step wifi wifi
	[ -z "$peer" ] || [ $((round % 10)) != 0 ] || step wifi_again wifi_again
	[ $((round % 5)) != 3 ] || step btscan btctl scan 5
	[ $((round % 25)) != 5 ] || step fstrim fstrim -a
	step kernel kernel
	rm -rf t net.rx
	sync; kmemstat -d > /dev/null; sleep 1; kmemstat -ds > k.mem
	echo "$round $(date +%s) $(sed -n '1,2p' k.mem | tr '\n' ' ')" >> mem
	{ echo "== round $round"; cat k.mem; ps -axo rss,command | sed 's/^/ps /'; } >> mem.full
	say "round $round done, $bad failed so far; $(uptime | sed 's/.*up/up/;s/, [0-9]* user.*//')"
	sync; sleep 45
done
say "end: $round rounds, $bad failed"
