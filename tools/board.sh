#!/bin/sh
# Drive test boots on the Arduino UNO Q over adb.
#
#   board.sh install    copy the loader, add a boot entry, set up the RAM log
#   board.sh boot       boot our kernel once (next reset returns to Debian)
#   board.sh log        after it comes back: show our kernel's log
#   board.sh run        install + boot + wait + log
#   board.sh uninstall  undo everything install changed
#
# Without Debian (over the USB console):
#   board.sh esp-setup  make our loader the default boot entry (one-time)
#   board.sh upgrade    install obj/base.tgz + try the new kernel once,
#                       promote it to known-good if it comes up
#   board.sh reboot     reboot and wait for the console
#
# Needs passwordless sudo for the "arduino" user on the board.
set -e
cd "$(dirname "$0")/.."

ESP=/boot/efi
MSGBUF_ADDR=0xb8000000		# top 128 MiB of RAM, hidden from Debian
MSGBUF_SIZE=0x100000
LINUX_MEM=1899M			# 1003 MiB (bank 0) + 896 MiB of bank 1
OPTS="oneshot msgbuf=$MSGBUF_ADDR,$MSGBUF_SIZE panic=reboot autoreboot=${AUTOREBOOT:-90} ${KOPTS}"

sh_board() { adb shell "$@"; }
need_sudo() {
	sh_board 'sudo -n true' >/dev/null 2>&1 || {
		echo "board: passwordless sudo is not set up. On the board run:" >&2
		echo "  echo 'arduino ALL=(ALL) NOPASSWD:ALL' | sudo tee /etc/sudoers.d/claude" >&2
		exit 1
	}
}

install() {
	need_sudo
	make -s
	adb push obj/efiboot.efi /tmp/unoq.efi >/dev/null
	sh_board "set -e
	sudo mkdir -p $ESP/EFI/unoq
	sudo cp /tmp/unoq.efi $ESP/EFI/unoq/unoq.efi
	[ -f $ESP/EFI/unoq/loader.conf.orig ] || sudo cp $ESP/loader/loader.conf $ESP/EFI/unoq/loader.conf.orig
	printf 'title   unoq (test kernel)\nefi     /EFI/unoq/unoq.efi\noptions $OPTS\n' | sudo tee $ESP/loader/entries/unoq.conf >/dev/null
	for e in $ESP/loader/entries/*.conf; do
		case \$e in */unoq.conf) continue;; esac
		grep -q 'mem=$LINUX_MEM' \$e || { sudo cp \$e \$e.unoq-bak; sudo sed -i 's/^options .*/& mem=$LINUX_MEM/' \$e; }
	done
	echo 'options ramoops mem_address=$MSGBUF_ADDR mem_size=$MSGBUF_SIZE console_size=$MSGBUF_SIZE record_size=0 pmsg_size=0 ftrace_size=0 ecc=0 mem_type=1' | sudo tee /etc/modprobe.d/unoq-ramoops.conf >/dev/null
	echo ramoops | sudo tee /etc/modules-load.d/unoq-ramoops.conf >/dev/null
	sync"
	echo "installed: $ESP/EFI/unoq/unoq.efi, entry unoq.conf ($OPTS)"
	echo "note: Debian now boots with mem=$LINUX_MEM (reboot Debian once before the first test)"
}

boot() {
	need_sudo
	sh_board "set -e
	printf 'default unoq.conf\ntimeout 0\n' | sudo tee $ESP/loader/loader.conf >/dev/null
	sync; sudo systemctl reboot" || true
	echo "board: rebooting into the test kernel"
}

wait_back() {
	echo "board: waiting for Debian to come back (watchdog/autoreboot)..."
	adb wait-for-device
	until sh_board 'test -e /sys/fs/pstore' 2>/dev/null; do sleep 2; done
	sleep 5
}

log() {
	need_sudo
	sh_board 'sudo cat /sys/fs/pstore/console-ramoops-0 2>/dev/null ||
	    { echo "(no console-ramoops record; dmesg:)"; sudo dmesg | grep -i ramoops; }'
}

uninstall() {
	need_sudo
	sh_board "set -e
	[ -f $ESP/EFI/unoq/loader.conf.orig ] && sudo cp $ESP/EFI/unoq/loader.conf.orig $ESP/loader/loader.conf
	for b in $ESP/loader/entries/*.unoq-bak; do [ -e \"\$b\" ] && sudo mv \"\$b\" \"\${b%.unoq-bak}\"; done
	sudo rm -rf $ESP/EFI/unoq $ESP/loader/entries/unoq.conf /etc/modprobe.d/unoq-ramoops.conf /etc/modules-load.d/unoq-ramoops.conf
	sync"
	echo "uninstalled (Debian boots without mem= after its next reboot)"
}

# One full cycle, whatever happens: console, crash dump, or autoreboot.
test_cycle() {
	echo "board: waiting for Debian (adb)..."
	adb wait-for-device
	install
	boot
	sleep 10
	for i in $(seq 1 90); do
		u=$(lsusb)
		case "$u" in
		*1209:0001*)
			echo "board: USB console is up:"; ls -l /dev/ttyACM* 2>/dev/null
			echo "  attach with:  screen /dev/ttyACM0 115200"
			return 0 ;;
		*05c6:900e*)
			echo "board: crash dump mode; reading the kernel log over Sahara"
			sudo python3 tools/sahara-dump.py --usbreset --len 0x8000 --reset |
			    sed -n '/----- kernel log/,/----- end/p'
			return 0 ;;
		*2341:*)
			if adb shell true 2>/dev/null; then
				echo "board: back in Debian (autoreboot); pstore log:"
				sleep 8; log; return 0
			fi ;;
		esac
		sleep 3
	done
	echo "board: no console, no dump, no Debian after 5 min; power-cycle it"
	sudo dmesg | tail -6
}

# ---- without Debian: everything over the USB console (tools/con.py) ----
#
# ESP layout: systemd-boot -> \EFI\unoq\good.efi (known good).  If
# \EFI\unoq\try exists, good.efi deletes it and chainloads unoq.efi once,
# so a bad update costs one reset, never the board.

CON=tools/con.py
ESPDEV=/dev/sd0i
BOOTOPTS="msgbuf=$MSGBUF_ADDR,$MSGBUF_SIZE panic=reboot emmc=rw root=sd0a"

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

# one-time: our entry as the default, Debian's boot files removed
esp_setup() {
	make -s
	$CON put obj/efiboot.efi /tmp/unoq.efi
	printf 'title   unoq\nefi     /EFI/unoq/good.efi\noptions %s\n' \
	    "$BOOTOPTS" > obj/unoq.conf
	printf 'default unoq.conf\ntimeout 0\n' > obj/loader.conf
	$CON put obj/unoq.conf /tmp/unoq.conf
	$CON put obj/loader.conf /tmp/loader.conf
	$CON sh "set -e; E=$ESPDEV
	mcopy -o -i \$E /tmp/unoq.efi ::/EFI/unoq/good.efi
	mcopy -o -i \$E /tmp/unoq.efi ::/EFI/unoq/unoq.efi
	mcopy -o -i \$E /tmp/unoq.conf ::/loader/entries/unoq.conf
	mcopy -o -i \$E /tmp/loader.conf ::/loader/loader.conf
	mcopy -o -i \$E /tmp/loader.conf ::/EFI/unoq/loader.conf.orig
	mtype -i \$E ::/loader/loader.conf; mtype -i \$E ::/loader/entries/unoq.conf
	mdir -i \$E ::/EFI/unoq" 300
}

# new userland + kernel; the kernel is tried once and promoted only if
# it comes up with the new build id
upgrade() {
	# base.tgz (and the ramdisk in the loader) only come from the userland
	# build; plain make would ship a stale /etc/rc or stale binaries
	tools/build-userland.sh >obj/userland.log 2>&1 ||
	    { tail -20 obj/userland.log; exit 1; }
	make -s
	id=$(sed -n 's/.*"\(.*\)".*/\1/p' obj/buildid.c)
	$CON put obj/base.tgz /tmp/base.tgz
	$CON put obj/efiboot.efi /tmp/unoq.efi
	$CON sh "set -e; cd / && tar -xzpf /tmp/base.tgz && rm /tmp/base.tgz
	sync; unoq-verify | tail -1
	mcopy -o -i $ESPDEV /tmp/unoq.efi ::/EFI/unoq/unoq.efi
	: > /tmp/try; mcopy -o -i $ESPDEV /tmp/try ::/EFI/unoq/try" 600
	echo "board: trying $id"
	con_reboot
	now=$($CON sh 'uname -v' | tr -d '\r\n')
	if [ "$now" != "$id" ]; then
		echo "board: came back with '$now', not $id: known-good kept" >&2
		return 1
	fi
	$CON sh "mcopy -o -i $ESPDEV ::/EFI/unoq/unoq.efi /tmp/u.efi &&
	    mcopy -o -i $ESPDEV /tmp/u.efi ::/EFI/unoq/good.efi && rm /tmp/u.efi" 300
	echo "board: $id is running and is now the known-good kernel"
}

case "$1" in
test) test_cycle ;;
esp-setup) esp_setup ;;
upgrade) upgrade ;;
reboot) con_reboot ;;
install) install ;;
boot) boot ;;
log) log ;;
run) install; boot; sleep 15; wait_back; log ;;
uninstall) uninstall ;;
*) sed -n '2,10p' "$0"; exit 1 ;;
esac
