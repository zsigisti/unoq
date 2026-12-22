cd /tmp/ra; mount | grep home; sysctl -n kern.version | head -1
rm -rf d /home/ra; mkdir d /home/ra
bin/dash bench.sh /tmp/ra/bin /tmp/ra/d /tmp/ra/w.tar.zst ram
rm -rf d
echo == disk
bin/dash bench.sh /tmp/ra/bin /home/ra /tmp/ra/w.tar.zst disk
REMOUNT='umount /home && mount /dev/sd0d /home' bin/dash cold.sh /tmp/ra/bin /home/ra
rm -rf /home/ra
echo ALLRUN
