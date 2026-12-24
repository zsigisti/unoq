#!/bin/ksh
# wifiwatch: brings the Wi-Fi back when it is stuck.  modemd(8) starts the
# modem processor again by itself after a crash; this looks whether that
# worked, and at what the modem doesn't notice.  Started by rc when
# wifi_reboot=YES; its log is /var/log/wifiwatch.
#
#   modemd or wcn0 gone                 reboot
#   modem down (crashed, stopped, ...)  2 min: reboot
#   the driver has given up             30 s: start the modem again
#   gateway silent on a live link       1 min: wcn0 down and up;
#                                       3 min: start the modem again
#   no link (the router may be off)     15 min: start the modem again
#
# If starting the modem again didn't help, the next step is a reboot.
# Reboots in a row wait longer and longer (5 min, 10, 20 ... 4 h after the
# boot), so a dead router or broken firmware can't make the board loop.
# An hour of working Wi-Fi starts that over.
PATH=/bin:/sbin:/usr/bin:/usr/sbin
MPSS=${MPSS:-/dev/mpss} COUNT=/var/db/modem/reboots LOG=/var/log/wifiwatch
STEP=15
n=$(cat $COUNT 2>/dev/null); case $n in ''|*[!0-9]*) n=0;; esac
up=0 good=0 silent=0 nolink=0 down=0 stuck=0 hups=0 told=

say() { echo "$(date '+%Y-%m-%d %H:%M:%S') $*" >> $LOG; }

restart() {
	min=0
	if [ $n -gt 0 ]; then
		i=$n min=150
		while [ $i -gt 0 ] && [ $min -lt 14400 ]; do
			min=$((min * 2)) i=$((i - 1))
		done
	fi
	if [ $up -lt $min ]; then
		[ "$told" = "$1" ] || say "$1: reboot number $((n + 1)) at $min s"
		told=$1
		return
	fi
	say "$1: rebooting"
	echo $((n + 1)) > $COUNT
	sync
	reboot
	sleep 60
}

# the modem processor again; if that has been tried already, everything
again() {
	silent=0 nolink=0 stuck=0
	if [ $hups -gt 0 ]; then
		restart "$1"
		return
	fi
	hups=1
	say "$1: starting the modem again"
	kill -HUP $(ps -axo pid,comm | sed -n 's/^ *\([0-9]*\) modemd$/\1/p')
}

say "started, $n reboots in a row so far"
while sleep $STEP; do
	up=$((up + STEP))
	if ! ps -axo comm | grep -qx modemd; then
		restart "modemd is gone"; continue
	fi
	read -r s < $MPSS
	case $s in
	*stuck*) stuck=$((stuck + STEP))
		[ $stuck -ge 30 ] && again "the Wi-Fi firmware is stuck"
		continue ;;
	running*) [ $down -gt 0 ] && say "the modem runs again"
		down=0 stuck=0 ;;
	*)	[ $down -eq 0 ] && say "the modem has $s"
		good=0 silent=0 nolink=0 down=$((down + STEP))
		[ $down -ge 120 ] && restart "the modem doesn't come back"
		continue ;;
	esac
	if ! s=$(ifconfig wcn0 2>/dev/null); then
		restart "no wcn0"; continue
	fi
	case $s in
	*"status: active"*"inet "*) ;;
	*)	good=0 silent=0 nolink=$((nolink + STEP))
		[ $nolink -ge 900 ] && again "no link"
		continue ;;
	esac
	nolink=0
	gw=$(route -n show -inet |
	    sed -n '/wcn0/s/^default  *\([0-9.]*\) .*/\1/p' | head -1)
	if [ -z "$gw" ] || ping -q -c 2 -w 2 "$gw" >/dev/null 2>&1; then
		silent=0 good=$((good + STEP)) told=
		[ $good -ge 600 ] && hups=0
		[ $good -ge 3600 ] && [ $n -gt 0 ] && n=0 && rm -f $COUNT
		continue
	fi
	good=0 silent=$((silent + STEP))
	if [ $silent -eq 60 ]; then
		say "$gw is silent: wcn0 down and up"
		ifconfig wcn0 down; ifconfig wcn0 up
	fi
	[ $silent -ge 180 ] && again "$gw is silent"
done
