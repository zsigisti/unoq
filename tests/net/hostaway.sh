#!/bin/sh
# The PC goes away, as when it is switched off, with the board still powered:
# is the board there over Wi-Fi all the time, and back on the cable after it?
#
# usage: tests/net/hostaway.sh <usb port> <board's Wi-Fi address> [seconds]
#   usb port: a directory of the PC's /sys/bus/usb/devices with a file
#   "disable", such as 3-4:1.0/3-4-port2 (lsusb -t shows where the board is)
# Needs sudo for that file.  Run it on a PC that has Wi-Fi or a cable to the
# same network.
set -u
cd "$(dirname "$0")/../.."
[ $# -ge 2 ] || { sed -n 2,11p "$0"; exit 2; }
P=/sys/bus/usb/devices/$1/disable; ip=$2; secs=${3:-20} bad=0
[ -e "$P" ] || { echo "no $P"; exit 2; }
on() { echo 0 | sudo tee "$P" >/dev/null; }
tools/arduq -u true || exit 1
trap on EXIT INT TERM
echo 1 | sudo tee "$P" >/dev/null
sleep 3				# 1.5 s until the board notices
end=$(($(date +%s) + secs)); n=0
while [ "$(date +%s)" -lt $end ]; do
	ping -c 1 -W 1 "$ip" >/dev/null 2>&1 || bad=$((bad + 1))
	n=$((n + 1)); sleep 1
done
[ $bad = 0 ] && echo "PASS $n of $n pings over Wi-Fi" || echo "FAIL $bad of $n pings lost"
tools/arduq -w 'ifconfig ecm0' | grep -q 'no carrier' && echo "PASS ecm0 has no carrier" ||
    { echo "FAIL ecm0 has no carrier"; bad=1; }
on; trap - EXIT INT TERM
i=0; until timeout 5 tools/arduq -u true 2>/dev/null; do
	i=$((i + 1)); [ $i -lt 30 ] || { echo "FAIL not back on the cable"; exit 1; }; sleep 1
done
echo "PASS back on the cable"
[ $bad = 0 ]
