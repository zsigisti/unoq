#!/bin/ksh
# Check installed files against /etc/unoq.manifest (hassh64 + path).
m=${1:-/etc/unoq.manifest}
n=0; bad=0
while read h f; do
	n=$((n+1))
	g=$(hassh64 -f "$f" 2>/dev/null)
	[ "${g%% *}" = "$h" ] || { bad=$((bad+1)); echo "differs: $f"; }
done < "$m"
echo "$n files checked, $bad differ"
[ $bad -eq 0 ]
