#!/bin/sh
# Build the ipc tests into <root>/usr/tests/ipc (default obj/root).
set -e
cd "$(dirname "$0")/../.."
R=${1:-obj/root}
D=$R/usr/tests/ipc
mkdir -p $D
for t in tests/ipc/*_test.c; do
	n=$(basename $t .c)
	tools/xcc -O2 -Wall -o $D/$n $t -lutil
done
install -m 755 tests/ipc/run.sh $D/run.sh
