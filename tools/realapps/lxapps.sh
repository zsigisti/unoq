#!/bin/sh
# Real programs on stock Linux (see realapps/README): RAM, then ext4 on the
# blocks of unoq's /home/lend.img, then crux.  Run by linux-bench.sh.
mark() { echo "-- $* (up $(cut -d" " -f1 /proc/uptime), $(date "+%F %T"))"; sync; }
export PATH=/usr/local/sbin:/usr/sbin:/usr/bin:/sbin:/bin
/usr/bin/tar --version | head -1; /usr/bin/ls --version | head -1
mark udev
# a normal Linux system: udev loads the drivers for what the device tree describes
mkdir -p /run/udev; /usr/lib/systemd/systemd-udevd --daemon 2>&1 | tail -2
udevadm trigger --type=subsystems --action=add; udevadm trigger --type=devices --action=add
udevadm settle --timeout=60; sleep 5
# the RTC driver has just put the clock back to 1970 (no battery, and unoq
# keeps its offset elsewhere): with files newer than its index, git reads every
# one of them again at each status and commit
date -s @$(($(cat /now) + $(cut -d. -f1 /proc/uptime)))
for f in scaling_driver scaling_governor scaling_available_governors scaling_available_frequencies cpuinfo_min_freq cpuinfo_max_freq scaling_cur_freq; do echo "after udev $f: $(cat $CF/$f 2>/dev/null)"; done
ls /sys/class/udc
mark gadget
# The PC side needs 10.0.0.1 within two minutes, or crux has no TCP numbers.
# There the interface has another name than unoq's (IF):
#   nmcli dev set IF managed no; ip addr add 10.0.0.1/24 dev IF; ip link set IF up
echo "== usb gadget"
modprobe usb_f_ncm 2>/dev/null || { insmod /libcomposite.ko; insmod /u_ether.ko; insmod /usb_f_ncm.ko; } 2>&1
mount -t configfs none /sys/kernel/config 2>/dev/null
G=/sys/kernel/config/usb_gadget/g1; mkdir -p $G; cd $G
echo 0x1209 > idVendor; echo 0x0003 > idProduct
mkdir -p strings/0x409 configs/c.1 functions/ncm.usb0
echo lxbench > strings/0x409/manufacturer; echo "UNO Q stock Linux" > strings/0x409/product; echo 0001 > strings/0x409/serialnumber
echo 02:00:00:55:4e:11 > functions/ncm.usb0/host_addr
echo 02:00:00:55:4e:12 > functions/ncm.usb0/dev_addr
ln -s functions/ncm.usb0 configs/c.1/
i=0; while [ -z "$(ls /sys/class/udc 2>/dev/null)" ] && [ $i -lt 30 ]; do sleep 1; i=$((i+1)); done
ls /sys/class/udc > UDC; echo "udc $(cat UDC) after $i s"
cd /
IF=$(cat $G/functions/ncm.usb0/ifname); echo "if $IF"
ip link set $IF up; ip addr add 10.0.0.2/24 dev $IF
mark ping
i=0; until ping -c1 -W1 10.0.0.1 >/dev/null 2>&1 || [ $i -ge 120 ]; do i=$((i+1)); done
echo "ping 10.0.0.1 after $i tries; speed $(cat /sys/class/udc/*/current_speed)"
cd /; ip link set lo up; mkdir -p /tmp /d; mount -t tmpfs tmpfs /tmp; mkdir -p /tmp/d
echo "thp $(cat /sys/kernel/mm/transparent_hugepage/enabled)"
for r in 1 2; do
	mark "apps-ram $r"
	mkdir -p /tmp/d; /ra/dash /ra/bench.sh /ra /tmp/d /ra/w.tar.zst ram 2>&1; rm -rf /tmp/d
done
mark "without huge pages"
echo never > /sys/kernel/mm/transparent_hugepage/enabled
mkdir -p /tmp/d; cd /tmp/d; /ra/zstd -qdf /ra/w.tar.zst -o w.tar; tar xf w.tar; cd w; export PATH=/ra:$PATH
rt nothp-lua-cpu 3 lua cpu.lua
rt nothp-zstd-3-1thread 3 zstd -qf -3 -T1 ../w.tar -o ../w.z1
rt nothp-zstd-decompress 3 zstd -qdf ../w.z1 -o ../w.out
rt nothp-compile-sqlite 3 tcc -nostdinc -c sqlite3i.c -o s.o
rt nothp-sqlite-speedtest 2 dash -c 'rm -f t.db; speedtest1 --size 20 t.db'
cd /; rm -rf /tmp/d; echo always > /sys/kernel/mm/transparent_hugepage/enabled
echo == disk
modprobe dm-mod; modprobe ext4; [ -e /dev/mapper/control ] || { mkdir -p /dev/mapper; mknod /dev/mapper/control c 10 236; }
P=mmcblk0p68	# unoq's /home; lend refuses it unless every block is lend.img's
if lend dm /dev/$P $(cat /sys/class/block/$P/start) /ra/map lend; then
	export REMOUNT='umount /d && echo 3 > /proc/sys/vm/drop_caches && mount -t ext4 /dev/lend /d'
	# mke2fs tells the card that these blocks are free, as fstrim does on
	# unoq before its run (unoq-run.sh); then the card gets a minute
	mke2fs -q -t ext4 /dev/lend && mount -t ext4 /dev/lend /d && grep ' /d ' /proc/mounts && sleep 60 &&
	for r in 1 2; do
		mark "apps-disk $r"
		/ra/dash /ra/bench.sh /ra /d /ra/w.tar.zst disk 2>&1
		/ra/dash /ra/cold.sh /ra /d 2>&1; cd /; rm -rf /d/*
	done
	umount /d
fi
[ -x /ra/crux ] || exit 0
mark crux
export HOME=/tmp
for r in 1 2; do /ra/crux unoq --no-history --raw-dev /dev/mmcblk0 --dir /tmp --peer 10.0.0.1:5201 2>/dev/null | sed -n '/=== crux unoq/,$p'; mark "crux $r done"; done
