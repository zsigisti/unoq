#!/bin/sh
# keep the log on disk as we go: if the board resets, what ran so far survives
mark() { echo "-- $* (up $(cut -d" " -f1 /proc/uptime))"; sync; }
ls -l /dev/watchdog* 2>&1; for f in identity state timeout; do echo "wdt $f: $(cat /sys/class/watchdog/watchdog0/$f 2>&1)"; done
mark start
CF=/sys/devices/system/cpu/cpu0/cpufreq
echo "== system"; uname -a; nproc; grep -E "MemTotal|MemFree" /proc/meminfo
for f in scaling_driver scaling_governor scaling_available_governors scaling_available_frequencies cpuinfo_min_freq cpuinfo_max_freq scaling_cur_freq; do echo "$f: $(cat $CF/$f 2>/dev/null)"; done
echo "thp: $(cat /sys/kernel/mm/transparent_hugepage/enabled 2>/dev/null)"
for d in /sys/block/mmcblk0/device; do echo "emmc: $(cat $d/name 2>/dev/null) $(cat /sys/kernel/debug/mmc0/ios 2>/dev/null | tr '\n' ' ')"; done
mark udev
# a normal Linux system: udev loads the drivers for what the device tree describes
mkdir -p /run/udev; /usr/lib/systemd/systemd-udevd --daemon 2>&1 | tail -2
udevadm trigger --type=subsystems --action=add; udevadm trigger --type=devices --action=add
udevadm settle --timeout=60; sleep 5
for f in scaling_driver scaling_governor scaling_available_governors scaling_available_frequencies cpuinfo_min_freq cpuinfo_max_freq scaling_cur_freq; do echo "after udev $f: $(cat $CF/$f 2>/dev/null)"; done
ls /sys/class/udc
mark gadget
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
mark crux
export HOME=/tmp
run() { echo "== crux $1 (governor $(cat $CF/scaling_governor 2>/dev/null), cur $(cat $CF/scaling_cur_freq 2>/dev/null))"
  /crux unoq --no-history --raw-dev /dev/mmcblk0 --dir /tmp --peer 10.0.0.1:5201 2>/dev/null | sed -n '/=== crux unoq/,$p'; mark "run $1 done"; }
run 1; run 2
if [ -f $CF/scaling_governor ] && grep -q performance $CF/scaling_available_governors; then
  for c in /sys/devices/system/cpu/cpu*/cpufreq; do echo performance > $c/scaling_governor; done
  run performance
fi
