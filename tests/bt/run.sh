#!/bin/sh
# btd's protocol code on the host: tests, then random packets.
#   usage: tests/bt/run.sh [seconds of fuzzing, default 40]
# bttest: Bluetooth LE; brtest: classic links and sound; sbctest: the sound
# coding against libsbc (skipped without it).
cd "$(dirname "$0")/../.." || exit 1
B=userland/btd; O=obj/t; mkdir -p $O/fuzzlogs
bt="$B/smp.c $B/att.c $B/hog.c $B/hid.c $B/conn.c $B/crypto.c $B/log.c tests/bt/bttest.c -lcrypto"
br="$B/br.c $B/a2dp.c $B/sbc.c tests/bt/brtest.c -lm"
F="-g -O1 -Wall -Wextra -Wno-deprecated-declarations -Wno-unused-function -Wno-initializer-overrides -D_GNU_SOURCE -I$B -include tests/bt/compat.h"
SAN="address,undefined -fno-sanitize-recover=undefined"
for t in bt br; do
	eval "S=\$$t"
	clang $F -fsanitize=$SAN -o $O/${t}test $S || exit 1
	$O/${t}test || exit 1
done
if [ -f /usr/include/sbc/sbc.h ]; then
	clang -g -O2 -Wall -Wextra -fsanitize=address,undefined -o $O/sbctest tests/bt/sbctest.c -lsbc -lm &&
	$O/sbctest > $O/sbctest.log || { cat $O/sbctest.log; exit 1; }
	echo "sbctest: OK"
fi
[ "${1:-40}" = 0 ] && exit 0
T=$PWD
fuzz() {	# each in a directory of its own, for its workers' logs
	mkdir -p $T/obj/$1-corpus $T/$O/fuzzlogs/$1 && cd $T/$O/fuzzlogs/$1 && rm -f fuzz-*.log
	$T/$O/$1fuzz -max_total_time="$2" -workers=2 -jobs=2 -max_len=2048 -rss_limit_mb=700 \
	    -artifact_prefix=$T/$O/$1- -print_final_stats=1 $T/obj/$1-corpus > all.log 2>&1
	r=$?
	grep -hE 'number_of_executed_units|SUMMARY' fuzz-*.log
	[ $r = 0 ] && echo "$1fuzz: OK" || echo "$1fuzz: FAILED"
	return $r
}
for t in bt br; do
	eval "S=\$$t"
	clang $F -w -DFUZZ -fsanitize=fuzzer,$SAN -o $O/${t}fuzz $S || exit 1
done
(fuzz bt "${1:-40}") & p=$!
(fuzz br "${1:-40}"); r=$?
wait $p && exit $r
