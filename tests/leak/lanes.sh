#!/bin/sh
# The whole leak soak (qemu-leak.sh) in three QEMU machines at once: about
# four minutes.  A machine that hangs ends after $1 seconds (default 280) and
# counts as a failure.  To name the call sites of something that leaks, run
# qemu-leak.sh with that workload alone.
cd "$(dirname "$0")/../.."; T=${1:-280}; W=obj/leak; rc=0; mkdir -p $W
lane() {
	n=$1; shift
	printf 'leaksoak %s\necho lane-done=$?\nreboot\n' "$*" > $W/$n.txt
	truncate -s 1G $W/$n.img
	DISK=$W/$n.img tools/qemu-run.sh $T $W/$n.txt 2>&1 | tr -d '\r' > $W/$n.log
}
lane 1 fork_exit vfork_exec fork_exec_static fork_exec_dyn exec_fail threads \
    thread_exit_proc pipe socketpair fdpass tcp udp &
lane 2 net_errors route_socket pty pty_session fifo file unlinked_open \
    unlinked_mmap dirops kqueue sysv_sem sysv_shm sysv_msg &
lane 3 signals mmap cow_fork ptrace ktrace locks fds exit_open sysctl &
wait
for n in 1 2 3; do
	echo "lane $n: $(grep -a -c '^PASS' $W/$n.log) PASS"
	grep -a -E '^(LEAK|  site|  pool|  pages)|panic' $W/$n.log && rc=1
	grep -a -q '^lane-done=0' $W/$n.log || { echo "BAD lane $n: leaked, hung or crashed; last: $(grep -a '^PASS' $W/$n.log | tail -1)"; rc=1; }
done
rm $W/*.img; exit $rc
