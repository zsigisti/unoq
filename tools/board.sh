#!/bin/sh
# Drive the Arduino UNO Q running unoq, over its USB console (tools/con.py).
# PROFILE=infer board.sh upgrade installs that profile (default: base).
#
#   board.sh upgrade    build userland + kernel, install base.tgz, try
#                       the new kernel once, promote it to known-good if it
#                       comes up
#   board.sh try        kernel only: put efiboot.efi on the board as a
#                       one-time try boot, reboot, report what came up
#                       (promote with "board.sh promote"; TRYOPTS="..."
#                       boots it once with those options instead)
#   board.sh promote    make the running try kernel the known-good one
#   board.sh reboot     reboot and wait for the console
#   board.sh esp-setup  one-time: our loader as the default boot entry
#
# ESP layout: systemd-boot -> \EFI\unoq\good.efi (known good).  If
# \EFI\unoq\try exists, good.efi deletes it and chainloads unoq.efi once,
# so a bad update costs one reset, never the board.
set -e
cd "$(dirname "$0")/.."
P=${PROFILE:-base}; O=obj/$P; mkdir -p $O

CON=tools/con.py
ESPDEV=/dev/sd0i
BOOTOPTS="${BOOTOPTS:-msgbuf=0xb8000000,0x100000 panic=reboot emmc=rw root=sd0a qcuart qcrpm}"

# A file to the board: ssh over the cable (33 MB/s), else the console (1 MB/s)
put() {
	tools/arduq -u put "$1" "$2" >/dev/null 2>&1 && echo "put $1 -> $2" ||
	    $CON put "$1" "$2"
}

# Wait for our shell; answer a crash-dump reset (the watchdog-bite reset
# lands in Qualcomm's dump mode, which needs the host to continue).
wait_console() {
	for i in $(seq 1 100); do
		case "$(lsusb)" in
		*1209:0001*) $CON wait 20 && return 0 ;;
		*05c6:900e*) sudo python3 tools/sahara-dump.py --usbreset \
		    --len 0x100 --reset >/dev/null 2>&1 ;;
		esac
		sleep 3
	done
	echo "board: no console after 5 min" >&2
	return 1
}

con_reboot() {
	$CON sh 'reboot' 5 >/dev/null 2>&1 || true
	sleep 8
	wait_console
}
upgrade() {
	# base.tgz (and the ramdisk in the loader) only come from the userland
	# build; plain make would ship a stale /etc/rc or stale binaries
	tools/build-userland.sh $P >$O/userland.log 2>&1 ||
	    { tail -20 $O/userland.log; exit 1; }
	make -s PROFILE=$P
	id=$(sed -n 's/.*"\(.*\)".*/\1/p' $O/buildid.c)
	put $O/base.tgz /tmp/base.tgz
	put $O/efiboot.efi /tmp/unoq.efi
	$CON sh "set -e; cd / && tar -xzpf /tmp/base.tgz && rm /tmp/base.tgz
	sync; unoq-verify | tail -1
	mcopy -o -i $ESPDEV /tmp/unoq.efi ::/EFI/unoq/unoq.efi
	: > /tmp/try; mcopy -o -i $ESPDEV /tmp/try ::/EFI/unoq/try" 600
	echo "board: trying $id"
	con_reboot
	# drivers still print to the console while it answers
	now=$($CON sh 'uname -v' | tr -d '\r')
	if ! printf '%s\n' "$now" | grep -qxF "$id"; then
		echo "board: came back with '$now', not $id: known-good kept" >&2
		return 1
	fi
	$CON sh "mcopy -o -i $ESPDEV ::/EFI/unoq/unoq.efi /tmp/u.efi &&
	    mcopy -o -i $ESPDEV /tmp/u.efi ::/EFI/unoq/good.efi && rm /tmp/u.efi" 300
	echo "board: $id is running and is now the known-good kernel"
}

try_kernel() {
	make -s PROFILE=$P
	put $O/efiboot.efi /tmp/unoq.efi
	# TRYOPTS: boot options for this one try boot (the flag names the
	# image and its command line); empty keeps the boot entry's options
	if [ -n "$TRYOPTS" ]; then
		printf '\\EFI\\unoq\\unoq.efi\n%s\n' "$TRYOPTS" > $O/try
	else
		: > $O/try
	fi
	put $O/try /tmp/try
	$CON sh "set -e; mcopy -o -i $ESPDEV /tmp/unoq.efi ::/EFI/unoq/unoq.efi
	mcopy -o -i $ESPDEV /tmp/try ::/EFI/unoq/try; sync" 300
	con_reboot
	echo "board: running $($CON sh 'uname -v' | tr -d '\r')"
}

promote() {
	$CON sh "mcopy -o -i $ESPDEV ::/EFI/unoq/unoq.efi /tmp/u.efi &&
	    mcopy -o -i $ESPDEV /tmp/u.efi ::/EFI/unoq/good.efi && rm /tmp/u.efi" 300
	echo "board: $($CON sh 'uname -v' | tr -d '\r') is the known-good kernel"
}

esp_setup() {
	make -s PROFILE=$P
	put $O/efiboot.efi /tmp/unoq.efi
	printf 'title   unoq\nefi     /EFI/unoq/good.efi\noptions %s\n' \
	    "$BOOTOPTS" > $O/unoq.conf
	printf 'default unoq.conf\ntimeout 0\n' > $O/loader.conf
	put $O/unoq.conf /tmp/unoq.conf
	put $O/loader.conf /tmp/loader.conf
	$CON sh "set -e; E=$ESPDEV
	mcopy -o -i \$E /tmp/unoq.efi ::/EFI/unoq/good.efi
	mcopy -o -i \$E /tmp/unoq.efi ::/EFI/unoq/unoq.efi
	mcopy -o -i \$E /tmp/unoq.conf ::/loader/entries/unoq.conf
	mcopy -o -i \$E /tmp/loader.conf ::/loader/loader.conf
	mcopy -o -i \$E /tmp/loader.conf ::/EFI/unoq/loader.conf.orig
	mtype -i \$E ::/loader/loader.conf; mtype -i \$E ::/loader/entries/unoq.conf
	mdir -i \$E ::/EFI/unoq" 300
}

case "$1" in
upgrade) upgrade ;;
try) try_kernel ;;
promote) promote ;;
reboot) con_reboot ;;
esp-setup) esp_setup ;;
*) sed -n '2,15p' "$0"; exit 1 ;;
esac
