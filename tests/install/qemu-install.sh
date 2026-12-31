#!/bin/bash
# The installer (tools/install.py) against a QEMU machine that plays an UNO Q
# with Arduino's Linux: partitions like the board's, systemd-boot from a backup
# of the real boot partition, and an adb that works on it.  Then an interrupted
# install, and an update.
#   usage: tests/install/qemu-install.sh RELEASEDIR   (efiboot.efi, base.tgz, buildid.c)
#   ESP_TGZ: the boot partition (default ../backup/esp.tgz); KEEP=1 keeps the files
cd "$(dirname "$0")/../.." || exit 1
REL=$(realpath "${1:-obj/base}"); ESP_TGZ=${ESP_TGZ:-../backup/esp.tgz}
[ -f "$ESP_TGZ" ] || { echo "SKIP no $ESP_TGZ"; exit 0; }
T=$(mktemp -d "${TMPDIR:-/var/tmp}/unoq-qemu.XXXXXX"); fails=0
trap 'kill $(cat $T/qemu.pid 2>/dev/null) 2>/dev/null; [ -n "$KEEP" ] || rm -rf "$T"' EXIT
pass() { echo "PASS $*"; }
fail() { echo "FAIL $*"; fails=$((fails + 1)); }
check() { local n=$1; shift; if "$@" >/dev/null 2>&1; then pass "$n"; else fail "$n"; fi; }

# --- the board ---
python3 - "$T/disk.img" <<'P'
import binascii, struct, sys, uuid
# small partitions 1-66, then efi, rootfs, userdata
parts = [('p%d' % i, 131072 + i * 8, 8) for i in range(1, 67)]
parts += [('efi', 262144, 1048576), ('rootfs', 1310720, 2097152), ('userdata', 3407872, 1572864)]
secs = 4980736 + 33
ents = bytearray(72 * 128)
T = {'efi': 'c12a7328-f81f-11d2-ba4b-00a0c93ec93b', 'rootfs': 'b921b045-1df0-41c3-af44-4c6f280d3fae',
     'userdata': '0fc63daf-8483-4772-8e79-3d69d8477de4'}
for i, (n, a, l) in enumerate(parts):
    t = uuid.UUID(T.get(n, '98d2248d-7140-449f-a954-39d67bd6c3b4')).bytes_le
    ents[i * 128:i * 128 + 128] = struct.pack('<16s16sQQQ72s', t, uuid.uuid4().bytes_le, a,
                                              a + l - 1, 0, n.encode('utf-16le'))
def hdr(me, other, lba):
    h = bytearray(struct.pack('<8sIIIIQQQQ16sQIII', b'EFI PART', 0x10000, 92, 0, 0, me, other,
                  34, secs - 34, uuid.uuid4().bytes_le, lba, 72, 128, binascii.crc32(ents)))
    struct.pack_into('<I', h, 16, binascii.crc32(h))
    return bytes(h).ljust(512, b'\0')
mbr = bytearray(512); mbr[446 + 4] = 0xee; mbr[454:462] = struct.pack('<II', 1, secs - 1); mbr[510:] = b'\x55\xaa'
with open(sys.argv[1], 'wb') as f:
    f.truncate(secs * 512)
    f.write(mbr + hdr(1, secs - 1, 2) + ents)
    f.seek((secs - 19) * 512); f.write(ents + hdr(secs - 1, 1, secs - 19))
P
ESP="$T/disk.img@@$((262144 * 512))"
truncate -s 512M "$T/esp.img"; mkfs.fat -F 32 "$T/esp.img" >/dev/null
dd if="$T/esp.img" of="$T/disk.img" bs=1M seek=128 conv=notrunc,sparse status=none
mkdir "$T/esp" "$T/bin" "$T/dt" "$T/home"
tar -xzf "$ESP_TGZ" -C "$T/esp"; rm -rf "$T/esp/EFI/unoq" "$T"/esp/loader/entries/unoq.conf* "$T"/esp/dtb
printf 'timeout 0\nconsole-mode keep\n' >"$T/esp/loader/loader.conf"
mkfs.ext4 -q -E offset=$((1310720 * 512)) "$T/disk.img" 1g 2>/dev/null
printf 'arduino,imola\0qcom,qrb2210\0' >"$T/dt/compatible"
for p in 67:efi 68:rootfs 69:userdata; do
	mkdir -p "$T/sys/mmcblk0p${p%:*}"; echo "PARTNAME=${p#*:}" >"$T/sys/mmcblk0p${p%:*}/uevent"
done
export T ESP
cat >"$T/power-on" <<'P'
#!/bin/sh
exec qemu-system-aarch64 -M virt,gic-version=3,acpi=off -cpu cortex-a53 -smp 4 -m 2G \
  -bios /usr/share/edk2/aarch64/QEMU_EFI.fd -display none -monitor none -daemonize \
  -pidfile $T/qemu.pid -chardev pty,id=c,path=$T/tty,logfile=$T/console.log,logappend=on -serial chardev:c \
  -global virtio-mmio.force-legacy=false \
  -drive if=none,id=d0,format=raw,cache=unsafe,discard=unmap,file=$T/disk.img \
  -device virtio-blk-device,drive=d0,bootindex=0 \
  -netdev user,id=n0,hostfwd=tcp:127.0.0.1:5599-10.0.2.15:5599 -device virtio-net-device,netdev=n0
P
cat >"$T/bin/adb" <<'P'
#!/bin/sh
[ "$1" = devices ] && { echo "List of devices attached"; [ -e $T/tty ] || printf 'stock\tdevice\n'; exit; }
shift 2
map() { echo "$1" | sed "s,/tmp/unoq-install,$T/up,g; s,/sys/class/block,$T/sys,g; s,/proc/device-tree,$T/dt,g"; }
case $1 in
push) cp "$2" "$(map "$3")" ;;
shell) sh -c "$(map "$2")" ;;
esac
P
cat >"$T/bin/sudo" <<'P'
#!/bin/sh
# the board's: password "secret"
if [ "$1" = -n ]; then exit 1; fi
read -r p; [ "$p" = secret ] || exit 1
shift 3; exec "$@"
P
printf '#!/bin/sh\necho %s\n' "$T/esp" >"$T/bin/findmnt"
cat >"$T/bin/systemctl" <<'P'
#!/bin/sh
for f in $T/esp/*; do mcopy -s -Q -o -i $ESP $f ::/; done && $T/power-on
P
chmod +x "$T"/bin/* "$T/power-on"

# --- the installer, on a terminal of its own that answers ---
cat >"$T/drive.py" <<'P'
import os, pty, re, sys, time, select
stop, log, args = sys.argv[1], sys.argv[2], sys.argv[3:]
pid, fd = pty.fork()
if pid == 0:
    os.execvp(args[0], args)
ans = [(b'password on the board: ', b'secret\r'), (b'to go on: ', b'wipe\r'), (b'[Y/n]', b'y\r')]
buf = b''
with open(log, 'wb') as f:
    while True:
        try:
            d = os.read(fd, 4096)
        except OSError:
            break
        f.write(d); f.flush(); buf += d
        if stop != '-' and stop.encode() in buf:
            time.sleep(1); os.kill(pid, 9); break
        for q, a in ans:
            if q in buf:
                os.write(fd, a); buf = buf[buf.index(q) + len(q):]
sys.exit(os.waitstatus_to_exitcode(os.waitpid(pid, 0)[1]) & 255)
P
export UNOQ_INSTALL_TEST="{\"tty\":\"$T/tty\",\"disk\":\"vd0\",\"listen\":\"10.0.2.15\",\"connect\":\"127.0.0.1\",\"release\":\"$REL\",\"tag\":\"unoq-20990101-000000-abcdef0\"}"
# not the arduq of whoever runs this
PATH=$(echo "$PATH" | tr ':' '\n' | while read -r d; do [ -e "$d/arduq" ] || echo "$d"; done | paste -sd:)
export UNOQ_CONSOLE_LOCK="$T/lock"
inst() { # inst STOP LOG ARGS...
	local s=$1 l=$T/$2.log; shift 2
	HOME=$T/home UNOQ_RAW=file://$PWD PATH="$T/bin:$PATH" python3 "$T/drive.py" "$s" "$l" \
	    ./install.sh --backup "$T/backup" "$@"
}
board() { HOME=$T/home python3 - "$1" <<'P'
import os, sys, json
sys.path.insert(0, 'tools')
import install
b = install.Board(); b.wait(60); print(b.sh(sys.argv[1]))
P
}
reset() { kill "$(cat "$T/qemu.pid")"; sleep 1; rm -f "$T/tty"; "$T/power-on"; }

cp --sparse=always "$T/disk.img" "$T/before.img"
inst 'Making the file systems' first
check "backup is there" test -f "$T"/backup/*-emmc/emmc.img.zst
zstd -dcq "$T"/backup/*-emmc/emmc.img.zst >"$T/back.img"
check "backup: root and data partitions as they were" cmp -i $((1310720 * 512)) "$T/before.img" "$T/back.img"
mcopy -n -i "$T/back.img@@$((262144 * 512))" ::/loader/loader.conf "$T/lc" </dev/null
check "backup: starts Arduino's Linux" cmp "$T/lc" "$T/esp/EFI/unoq/loader.conf.orig"
rm -f "$T/back.img"

reset
inst - second --arduq && pass "interrupted install goes on" || fail "interrupted install goes on"
grep -q 'was interrupted' "$T/second.log" && pass "it was noticed" || fail "it was noticed"
check "no second backup" test "$(ls "$T/backup" | wc -l)" = 1
board 'mount; unoq-verify | tail -1; mdir -b -i /dev/vd0i ::/loader/entries' >"$T/state"
check "root on the disk" grep -q '^/dev/vd0a on / ' "$T/state"
check "one partition" sh -c "! grep -q ' on /home ' $T/state"
check "files are right" grep -q ' 0 differ' "$T/state"
check "only our boot entry" test "$(grep -c '^::/loader/entries/..*conf' "$T/state")" = 1
check "arduq installed" "$T/home/.local/bin/arduq" -h
check "GPT is valid" sgdisk -v "$T/disk.img"
sgdisk -p "$T/disk.img" | tail -3
check "the two Linux partitions are one" test "$(sgdisk -p "$T/disk.img" | grep -c ' userdata$')" = 0
check "it has a journal" grep -q 'ffs: /dev/vd0a: new .* journal' "$T/console.log"

board 'echo mine >/etc/rc.conf.local; echo hello >/home/file; sync' >/dev/null
# what a user can do to shipped files.  A manifest entry changed to match (or
# not) plays the part of an older release.
board 'set -e
as_shipped() { h=$(hassh64 -f $1); sed -i "s|^.* $1\$|${h%% *} $1|" /etc/unoq.manifest; }
echo "# mine" >>/etc/rc.conf
rm /etc/ntpd.conf
chmod 600 /etc/services
echo "# old release" >>/etc/profile; chmod 600 /etc/profile; as_shipped /etc/profile
echo "# mine" >>/etc/hosts
sed -i "s|^.* /etc/hosts\$|0000000000000000 /etc/hosts|" /etc/unoq.manifest
rm /usr/bin/uptime; ln -s /bin/ls /usr/bin/uptime
sync' >/dev/null
inst - third --force && pass "update" || fail "update"
check "update: backup has /home" sh -c "zstd -dcq $T/backup/*-files/root.tar.zst | tar -xO ./home/file | grep -qx hello"
check "update: backup has /" sh -c "zstd -dcq $T/backup/*-files/root.tar.zst | tar -tf - | grep -qx ./etc/rc"
board 'cat /etc/rc.conf.local /home/file' >"$T/state"
check "update: settings and /home kept" sh -c "grep -qx mine $T/state && grep -qx hello $T/state"
board 'grep -qx "# mine" /etc/rc.conf && echo edit-kept
[ -e /etc/rc.conf.new ] || echo no-needless-new
[ -e /etc/ntpd.conf ] || echo removed-stays
[ $(stat -f %Lp /etc/services) = 600 ] && echo mode-untouched
grep -q "old release" /etc/profile || echo unedited-replaced
[ $(stat -f %Lp /etc/profile) = 600 ] && echo mode-kept
grep -qx "# mine" /etc/hosts && echo conflict-kept
[ -f /etc/hosts.new ] && ! grep -q mine /etc/hosts.new && echo conflict-new
[ $(stat -f %Y /usr/bin/uptime) = /bin/ls ] && echo link-kept
[ -e /var/unoq-update ] || [ -e /var/db/unoq-update.manifest ] || echo nothing-left
unoq-verify || true' >"$T/state"
for c in edit-kept no-needless-new removed-stays mode-untouched unedited-replaced mode-kept \
    conflict-kept conflict-new link-kept nothing-left; do
	check "update: $c" grep -q "^$c" "$T/state"
done
check "update: only the user's files differ" test "$(grep '^differs:' "$T/state" |
    tr -d '\r' | cut -d' ' -f2 | paste -sd' ')" = "/etc/hosts /etc/ntpd.conf /etc/rc.conf"
check "update: it says what it kept" grep -q 'left as you had it: /etc/rc.conf' "$T/third.log"
[ $fails = 0 ] && echo "install: all passed" || { echo "install: $fails failed, logs in $T"; KEEP=1; exit 1; }
