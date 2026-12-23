#!/bin/sh
# Board USB-NCM throughput: ping, then N MiB of random data host->board
# and back board->host over plain nc, both checked with sha256.
#
# usage: tests/net/ncm-bench.sh [MiB] [board-ip] [host-ip]
#
# The host side needs an address on the board's link: duo-netd gives the
# board a LAN lease, without it the board falls back to 10.0.0.2/24 and
#   sudo ip addr add 10.0.0.1/24 dev <the cdc_ncm interface>
# is enough (NetworkManager must leave the interface unmanaged, and a
# host firewall must let the board connect in for board->host).  Data goes to the board's /tmp (tmpfs), so the eMMC is not
# measured.  Times are taken on the host, start to EOF, hashing excluded.
# Exit status is non-zero if a hash differs or a transfer fails.
set -u
cd "$(dirname "$0")/../.."
mb=${1:-100}; bip=${2:-10.0.0.2}; hip=${3:-10.0.0.1}
# ssh over the cable; the console mixes kernel messages into the answers
on() { timeout "$2" tools/arduq -u "$1"; }
w=$(mktemp -d "${TMPDIR:-/tmp}/ncm-bench.XXXXXX")
trap 'rm -rf "$w"' EXIT

ping -c 3 -i 0.2 -W 2 "$bip" >/dev/null || { echo "FAIL ping $bip"; exit 1; }

head -c $((mb * 1048576)) /dev/urandom > "$w/src"
want=$(sha256sum "$w/src" | cut -d' ' -f1)
rate() {	# bytes, nanoseconds -> MiB/s
	awk -v b="$1" -v ns="$2" 'BEGIN { printf "%.1f", b / 1048576 / (ns / 1e9) }'
}

# host -> board: board listens in the background, host sends
on "rm -f /tmp/ncm.rx; (nc -l $bip 19200 > /tmp/ncm.rx 2>/dev/null </dev/null &) ; sleep 1" 20 \
    >/dev/null 2>&1 || { echo "FAIL board listener"; exit 1; }
t0=$(date +%s%N)
nc -N -w 30 "$bip" 19200 < "$w/src" || { echo "FAIL host->board nc"; exit 1; }
t1=$(date +%s%N)
sleep 1
got=$(on "sha256 -q /tmp/ncm.rx" 120 | tr -d '\r\n')
in=$(rate $((mb * 1048576)) $((t1 - t0)))
[ "$got" = "$want" ] && ih=ok || ih=MISMATCH

# board -> host: host listens and times first byte to EOF (the console
# round trip that starts the board's nc is not part of the transfer)
python3 -c '
import socket, sys, time
s = socket.socket(); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
s.bind((sys.argv[1], 19201)); s.listen(1); s.settimeout(120)
c, _ = s.accept(); c.settimeout(60)
with open(sys.argv[2], "wb") as f:
    d = c.recv(1 << 20); t0 = time.monotonic_ns()
    while d:
        f.write(d); d = c.recv(1 << 20)
print(time.monotonic_ns() - t0)
' "$hip" "$w/back" > "$w/ns" &
lp=$!
sleep 1
on "nc -N $hip 19201 < /tmp/ncm.rx; rm -f /tmp/ncm.rx" 600 >/dev/null
wait $lp
out=$(rate "$(wc -c < "$w/back")" "$(cat "$w/ns")")
[ "$(sha256sum "$w/back" | cut -d' ' -f1)" = "$want" ] && oh=ok || oh=MISMATCH

echo "host->board $in MiB/s ($mb MiB, sha256 $ih)"
echo "board->host $out MiB/s ($mb MiB, sha256 $oh)"
[ "$ih" = ok ] && [ "$oh" = ok ]
