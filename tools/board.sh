#!/bin/sh
# Drive test boots on the Arduino UNO Q over adb.
#
#   board.sh install    copy the loader, add a boot entry, set up the RAM log
#   board.sh boot       boot our kernel once (next reset returns to Debian)
#   board.sh log        after it comes back: show our kernel's log
#   board.sh run        install + boot + wait + log
#   board.sh uninstall  undo everything install changed
#
# Needs passwordless sudo for the "arduino" user on the board.
set -e
cd "$(dirname "$0")/.."

ESP=/boot/efi
MSGBUF_ADDR=0xb8000000		# top 128 MiB of RAM, hidden from Debian
MSGBUF_SIZE=0x100000
LINUX_MEM=1899M			# 1003 MiB (bank 0) + 896 MiB of bank 1
OPTS="oneshot msgbuf=$MSGBUF_ADDR,$MSGBUF_SIZE panic=reboot autoreboot=${AUTOREBOOT:-90}"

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

case "$1" in
install) install ;;
boot) boot ;;
log) log ;;
run) install; boot; sleep 15; wait_back; log ;;
uninstall) uninstall ;;
*) sed -n '2,10p' "$0"; exit 1 ;;
esac
