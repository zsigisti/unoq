#!/bin/sh
# Run the ipc tests; FIFO tests on tmpfs (/tmp) and, if given, an FFS dir.
cd /usr/tests/ipc || exit 1
for t in *_test; do
	case $t in fifo_test) continue;; esac
	./$t
done
./fifo_test /tmp
[ -n "$1" ] && ./fifo_test "$1"
echo "ipc tests done"
