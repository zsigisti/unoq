#!/bin/sh
# btd's protocol code on the host: tests, then random packets.
#   usage: tests/bt/run.sh [seconds of fuzzing, default 40]
cd "$(dirname "$0")/../.." || exit 1
B=userland/btd; O=obj/t; mkdir -p $O obj/bt-corpus
S="$B/smp.c $B/att.c $B/hog.c $B/hid.c $B/conn.c $B/crypto.c $B/log.c tests/bt/bttest.c"
F="-g -O1 -Wall -Wextra -Wno-deprecated-declarations -Wno-unused-function -D_GNU_SOURCE -I$B -include tests/bt/compat.h"
clang $F -fsanitize=address,undefined -fno-sanitize-recover=undefined -o $O/bttest $S -lcrypto || exit 1
$O/bttest || exit 1
[ "${1:-40}" = 0 ] && exit 0
clang $F -DFUZZ -fsanitize=fuzzer,address,undefined -fno-sanitize-recover=undefined -o $O/btfuzz $S -lcrypto || exit 1
$O/btfuzz -max_total_time="${1:-40}" -workers=3 -jobs=3 -max_len=2048 -rss_limit_mb=700 \
    -artifact_prefix=$O/ -print_final_stats=1 obj/bt-corpus > $O/btfuzz.log 2>&1; r=$?
rm -f fuzz-[0-9].log.old; mkdir -p $O/fuzzlogs; mv -f fuzz-*.log $O/fuzzlogs/
grep -hE 'number_of_executed_units|SUMMARY' $O/fuzzlogs/*.log
[ $r = 0 ] && echo "btfuzz: OK" || { echo "btfuzz: FAILED"; exit 1; }
