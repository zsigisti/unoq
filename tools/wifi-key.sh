#!/bin/sh
# Give the board a network this PC knows: its name and key go from
# NetworkManager to /etc/hostname.wcn0 on the board (mode 600), and nowhere
# else.  usage: tools/wifi-key.sh NETWORK
set -eu
umask 077
cd "$(dirname "$0")/.."
f=$(mktemp /dev/shm/wk.XXXXXX)
trap 'rm -f "$f"' EXIT INT TERM
nmcli -s -g 802-11-wireless.ssid,802-11-wireless-security.psk --escape no \
    connection show "$1" | python3 -I -c '
import shlex, sys
ssid, psk = sys.stdin.read().splitlines()[:2]
if not psk:
    sys.exit("no saved key for this network")
print("join %s wpakey %s\ninet autoconf\nup" % (shlex.quote(ssid), shlex.quote(psk)))' >"$f"
tools/con.py put "$f" /etc/hostname.wcn0 >/dev/null
tools/con.py sh 'chmod 600 /etc/hostname.wcn0; ls -l /etc/hostname.wcn0' 5
