#!/bin/sh
# Run the ipc tests.  FIFO tests run on /tmp (tmpfs) and on $1 if given
# (a directory on FFS).  script(1) and ipcs/ipcrm are checked here too.
cd /usr/tests/ipc || exit 1
./pty_test
./sysv_test
./fifo_test /tmp
[ -n "$1" ] && ./fifo_test "$1"
rm -f /tmp/ts.log
script -c 'echo in-script-$((3*3)); test -t 0 && echo on-a-tty' /tmp/ts.log </dev/null >/dev/null
sleep 1
if grep -q in-script-9 /tmp/ts.log && grep -q on-a-tty /tmp/ts.log; then
	echo "PASS script records a session"
else
	echo "FAIL script records a session"; cat /tmp/ts.log
fi
./sysv_test mkipc >/dev/null
if ipcs | grep -q " 1234 "; then echo "PASS ipcs lists them"; else echo "FAIL ipcs lists them"; ipcs; fi
ipcrm -Q 1234 -M 1234 -S 1234
if ipcs | grep -q " 1234 "; then echo "FAIL ipcrm"; ipcs; else echo "PASS ipcrm removes them"; fi
echo "ipc tests done"
