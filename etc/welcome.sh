#!/bin/ksh
# welcome: what the machine is doing, shown at login (/etc/profile), then
# /etc/motd if you made one.  "touch ~/.hushlogin" keeps it quiet.
hot=
for t in $(sysctl -n hw.sensors 2>/dev/null | sed -n 's/^\([0-9]*\)\..* degC.*/\1/p'); do
	[ $t -gt ${hot:-0} ] && hot=$t
done
set -- $(vmstat 2>/dev/null | tail -1)
free=$4
all=$(($(sysctl -n hw.physmem) / 1048576))M
echo
echo "  $(uname -s) $(uname -v | sed 's/-[0-9]*\.[0-9]*.*//') on $(sysctl -n hw.product 2>/dev/null)"
# "9:55AM  up 3 mins, 0 users, ...": the first minute has no "up"
echo "  up      $(uptime | sed 's/^ *[^ ]* *//; s/^up *//; s/, *[0-9]* users*//; s/load averages/load/')"
[ -n "$hot" ] && echo "  cpu     $hot C"
echo "  memory  $free free of $all"
df -h / | awk 'NR == 2 { print "  disk    " $3 " used of " $2 " (" $5 ")" }'
ifconfig | awk '/^[a-z]+[0-9]+:/ { i = $1 }
    /inet / && i != "lo0:" { n = n "  " substr(i, 1, length(i) - 1) " " $2 }
    END { if (n != "") print "  net   " n }'
echo
[ -s /etc/motd ] && cat /etc/motd
exit 0
