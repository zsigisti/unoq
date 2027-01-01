#!/bin/bash
# The installer (tools/install.py) against a QEMU machine that plays an UNO Q
# with Arduino's Linux: partitions like the board's, systemd-boot, and an adb
# that works on it.
#
#   usage: tests/install/qemu-install.sh RELEASEDIR [PART...]
#
# RELEASEDIR has efiboot.efi, base.tgz and buildid.c.  "fresh" installs once and
# keeps the disk as it was at every step of the writing, which is what a power cut
# there leaves.  The other parts start from one of those disks, each on a machine of
# its own, JOBS (default 3) at a time.
#
#   WORK=DIR   keep the disks there; then parts can be run one by one, after "fresh"
#   ESP_TGZ    the board's boot partition (default ../backup/esp.tgz; without
#              it systemd-boot comes from Debian, as in CI)
cd "$(dirname "$0")/../.." || exit 1
PARTS="loader gpt2 zero label newfs root done update rollback half tried restore"
REL=$(realpath "${1:-obj/base}"); shift
[ -f "$REL/base.tgz" ] || { echo "no release in $REL"; exit 1; }

if [ $# = 0 ]; then
	W=${WORK:-$(mktemp -d "${TMPDIR:-/var/tmp}/unoq-qemu.XXXXXX")}; mkdir -p "$W"
	WORK=$W "$0" "$REL" fresh || { echo "install: fresh failed, files in $W"; exit 1; }
	echo $PARTS | tr ' ' '\n' | WORK=$W xargs -P "${JOBS:-3}" -I{} \
	    sh -c '"$0" "$1" {} >"$WORK/{}.out" 2>&1; echo $? >"$WORK/{}.rc"; cat "$WORK/{}.out"' "$0" "$REL"
	bad=; for p in $PARTS; do [ "$(cat "$W/$p.rc" 2>/dev/null)" = 0 ] || bad="$bad $p"; done
	[ -z "$bad" ] || { echo "install: failed:$bad; files in $W"; exit 1; }
	[ -n "$WORK" ] || rm -rf "$W"
	echo "install: all passed"; exit 0
fi
if [ $# -gt 1 ]; then
	rc=0; for p; do "$0" "$REL" "$p" || rc=1; done; exit $rc
fi
part=$1; n=0
for p in fresh $PARTS; do [ "$p" = "$part" ] && break; n=$((n + 1)); done
[ -n "$WORK" ] && [ $n -le 12 ] || { echo "part $part: unknown, or no WORK"; exit 1; }
# no "unoq-install" in the name: the adb here rewrites that
W=$(realpath "$WORK"); T=$W/$part; PORT=$((5600 + n)); fails=0
rm -rf "$T"; mkdir -p "$T/bin" "$T/home"
export T PORT ESP="$T/disk.img@@$((262144 * 512))"
stopqemu() { kill "$(cat "$T/qemu.pid" 2>/dev/null)" 2>/dev/null; }
trap stopqemu EXIT
pass() { echo "PASS $part: $*"; }
fail() { echo "FAIL $part: $*"; fails=$((fails + 1)); }
check() { local n=$1; shift; if "$@" >/dev/null 2>&1; then pass "$n"; else fail "$n"; fi; }
finish() {
	[ $fails = 0 ] || { echo "$part: $fails failed, files in $T"; exit 1; }
	stopqemu; [ $part = fresh ] || rm -rf "$T"
	exit 0
}

# --- the board ---
ESP_TGZ=${ESP_TGZ-../backup/esp.tgz}
if [ $part = fresh ]; then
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
mkdir "$T/esp" "$T/dt"
if [ -f "$ESP_TGZ" ]; then tar -xzf "$ESP_TGZ" -C "$T/esp"
else tests/install/debian-esp.sh "$T/esp" || exit 1; fi
rm -rf "$T/esp/EFI/unoq" "$T"/esp/loader/entries/unoq.conf* "$T"/esp/dtb
printf 'timeout 0\nconsole-mode keep\n' >"$T/esp/loader/loader.conf"
mkfs.ext4 -q -E offset=$((1310720 * 512)) "$T/disk.img" 1g 2>/dev/null
printf 'arduino,imola\0qcom,qrb2210\0' >"$T/dt/compatible"
for p in 67:efi 68:rootfs 69:userdata; do
	mkdir -p "$T/sys/mmcblk0p${p%:*}"; echo "PARTNAME=${p#*:}" >"$T/sys/mmcblk0p${p%:*}/uevent"
done
fi
cat >"$T/power-on" <<'P'
#!/bin/sh
exec qemu-system-aarch64 -M virt,gic-version=3,acpi=off -cpu cortex-a53 -smp 4 -m 2G \
  -bios /usr/share/edk2/aarch64/QEMU_EFI.fd -display none -monitor none -daemonize \
  -pidfile $T/qemu.pid -chardev pty,id=c,path=$T/tty,logfile=$T/console.log,logappend=on -serial chardev:c \
  -global virtio-mmio.force-legacy=false \
  -drive if=none,id=d0,format=raw,cache=unsafe,discard=unmap,file=$T/disk.img \
  -device virtio-blk-device,drive=d0,bootindex=0 \
  -netdev user,id=n0,hostfwd=tcp:127.0.0.1:$PORT-10.0.2.15:5599 -device virtio-net-device,netdev=n0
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
ID=$(sed -n 's/.*"\(.*\)".*/\1/p' "$REL/buildid.c")
# what the machine runs is what the release has: "up to date", if it gets that far
SAME=unoq-20990101-000000-$(echo "$ID" | cut -d- -f2)
OTHER=unoq-20990101-000000-abcdef0
conf() { # conf RELEASEDIR TAG [MORE]
	export UNOQ_INSTALL_TEST="{\"tty\":\"$T/tty\",\"disk\":\"vd0\",\"listen\":\"10.0.2.15\",\"connect\":\"127.0.0.1\",\"port\":$PORT,\"image\":\"$T/disk.img\",\"release\":\"$1\",\"tag\":\"$2\"${3:+,$3}}"
}
conf "$REL" "$SAME"
# not the arduq of whoever runs this
PATH=$(echo "$PATH" | tr ':' '\n' | while read -r d; do [ -e "$d/arduq" ] || echo "$d"; done | paste -sd:)
export UNOQ_CONSOLE_LOCK="$T/lock"
inst() { # inst LOG ARGS...
	local l=$T/$1.log; shift
	HOME=$T/home UNOQ_RAW=file://$PWD PATH="$T/bin:$PATH" PYTHONDONTWRITEBYTECODE=1 \
	    python3 "$T/drive.py" - "$l" ./install.sh --backup "$T/backup" "$@"
}
board() { HOME=$T/home python3 -B - "$1" <<'P'
import sys
sys.path.insert(0, 'tools')
import install
b = install.Board(); b.wait(90); print(b.sh(sys.argv[1], check=False)[0])
P
}
power_on() { rm -f "$T/tty"; "$T/power-on" >/dev/null; }
power_cut() {
	local pid; pid=$(cat "$T/qemu.pid"); kill "$pid"	# which removes qemu.pid
	while kill -0 "$pid" 2>/dev/null; do sleep 0.2; done
	rm -f "$T/qemu.pid" "$T/tty"
}
from() { cp --sparse=always "$W/fresh/disk.img$1" "$T/disk.img"; power_on; }
said() { check "$1" grep -qa "$2" "$T/$3.log"; }
backups() { ls "$T/backup" 2>/dev/null | grep -c -- "$1"; }
espfile() { mcopy -n -i "$1@@$((262144 * 512))" "::$2" "$3" </dev/null; }

installed() {
	board 'mount; unoq-verify | tail -1; mdir -b -i /dev/vd0i ::/loader/entries; mdir -b -i /dev/vd0i ::/EFI/unoq' | tr -d '\r' >"$T/state"
	check "root on the disk" grep -q '^/dev/vd0a on / ' "$T/state"
	check "one partition" sh -c "! grep -q ' on /home ' $T/state"
	check "files are right" grep -q ' 0 differ' "$T/state"
	check "only our boot entry" test "$(grep -c '^::/loader/entries/..*conf' "$T/state")" = 1
	check "not marked as interrupted" sh -c "grep -q good.efi $T/state && ! grep -q installing $T/state"
	check "GPT is valid" sgdisk -v "$T/disk.img"
	check "the two Linux partitions are one" test "$(sgdisk -p "$T/disk.img" | grep -c ' userdata$')" = 0
}

# a release whose kernel does not start, with other files in it
bad_release() {
	local hash=$PWD/obj/host/hassh64
	[ -x "$hash" ] || { hash=$T/hassh64; cc -O2 -o "$hash" userland/hassh64/hassh64.c || exit 1; }
	mkdir -p "$T/rel" "$T/tree"; tar -xzpf "$REL/base.tgz" -C "$T/tree"
	(cd "$T/tree" || exit 1
	chmod u+w usr/bin/welcome etc/hosts etc/profile etc/unoq.manifest
	echo '# bad release' | tee -a usr/bin/welcome etc/hosts >>etc/profile
	mkdir usr/share/brandnew; echo new >usr/share/brandnew/file
	for f in /usr/bin/welcome /etc/hosts /etc/profile /usr/share/brandnew/file; do
		sed -i "\\|^[0-9a-f]* $f\$|d" etc/unoq.manifest
		echo "$("$hash" -f ".$f" | cut -d' ' -f1) $f" >>etc/unoq.manifest
	done)
	bsdtar -C "$T/tree" --uid 0 --gid 0 --uname root --gname wheel -czf "$T/rel/base.tgz" .
	head -c 100000 /dev/zero >"$T/rel/efiboot.efi"
	echo 'const char v[] = "base-abcdef0-20990101.000000";' >"$T/rel/buildid.c"
}
# the user's own, and what has to be there after an update was undone
mine() {
	board 'echo "# mine" >>/etc/hosts; echo hello >/home/file; chmod 600 /etc/profile; sync' >/dev/null
}
as_before() {
	board 'grep -q "bad release" /usr/bin/welcome /etc/hosts /etc/profile || echo old-files
[ -e /usr/share/brandnew ] || [ -e /etc/hosts.new ] || echo nothing-added
grep -qx "# mine" /etc/hosts && grep -qx hello /home/file && echo users-kept
[ $(stat -f %Lp /etc/profile) = 600 ] && echo mode-kept
[ -e /var/unoq-old ] || [ -e /var/unoq-update ] || [ -e /var/db/unoq-update.manifest ] || echo nothing-left
unoq-verify; uname -v' | tr -d '\r' >"$T/state"
	for c in old-files nothing-added users-kept mode-kept nothing-left; do
		check "$c" grep -q "^$c" "$T/state"
	done
	check "only the user's file differs" test "$(grep '^differs:' "$T/state" | paste -sd' ')" = "differs: /etc/hosts"
	check "the old kernel" grep -qxF "$ID" "$T/state"
}

case $part in
fresh)
	cp --sparse=always "$T/disk.img" "$T/before.img"
	conf "$REL" "$SAME" '"snap":["boot-files","loader","gpt2","zero","label","newfs","root"]'
	inst first --arduq && pass "install" || fail "install"
	installed
	check "arduq installed" "$T/home/.local/bin/arduq" -h
	check "it has a journal" grep -q 'ffs: /dev/vd0a: new .* journal' "$T/console.log"
	check "there is a log, without the password" sh -c "grep -q 'unoq-verify' $T/home/.local/state/unoq/*.log && ! grep -q secret $T/home/.local/state/unoq/*.log"
	zstd -dcq "$T"/backup/*-emmc/emmc.img.zst >"$T/back.img"
	check "backup: root and data partitions as they were" cmp -i $((1310720 * 512)) "$T/before.img" "$T/back.img"
	espfile "$T/back.img" /loader/loader.conf "$T/lc"
	check "backup: starts Arduino's Linux" cmp "$T/lc" "$T/esp/EFI/unoq/loader.conf.orig"
	# cut off here, a reset gives Arduino's Linux, and that is whole
	espfile "$T/disk.img.boot-files" /loader/loader.conf "$T/lc2"
	check "cut before loader.conf: starts Arduino's Linux" cmp "$T/lc2" "$T/lc"
	for s in boot-files loader; do
		check "cut at $s: Arduino's partitions untouched" \
		    cmp -i $((1310720 * 512)) "$T/before.img" "$T/disk.img.$s"
	done
	board sync >/dev/null; power_cut; rm -f "$T/back.img" ;;
loader)		# the next start is unoq, Arduino's Linux still whole
	from .loader
	inst log --no-arduq && pass "goes on" || fail "goes on"
	said "noticed" 'was interrupted' log
	check "a backup of its own" test "$(backups emmc)" = 1
	zstd -dcq "$T"/backup/*-emmc/emmc.img.zst >"$T/back.img"
	espfile "$T/back.img" /loader/loader.conf "$T/lc"
	check "that starts Arduino's Linux" cmp "$T/lc" "$W/fresh/lc"
	installed ;;
gpt2|zero|label|newfs)
	from ".$part"
	inst log --no-arduq && pass "goes on" || fail "goes on"
	said "noticed" 'was interrupted' log
	check "no second backup" test "$(backups emmc)" = 0
	installed ;;
root)		# complete, only the mark is still there
	from .root
	inst log --no-arduq && pass "nothing more to do" || fail "nothing more to do"
	said "up to date" 'up to date' log
	installed ;;
done)		# complete and in use, but the kernel can't mount it, with a mark
	cp --sparse=always "$W/fresh/disk.img.root" "$T/disk.img"
	espfile "$T/disk.img" /loader/entries/unoq.conf "$T/c"
	sed -i 's/root=vd0a/root=vd9a/' "$T/c"; : >"$T/m"
	mcopy -D o -o -i "$ESP" "$T/c" ::/loader/entries/unoq.conf </dev/null
	power_on
	inst log --no-arduq && pass "installs anew" || fail "installs anew"
	said "says what is lost" 'This erases it with all your files' log
	check "backed up first" test "$(backups emmc)" = 1
	installed ;;
update)
	from ""
	# what a user can do to shipped files.  A manifest entry changed to match (or
	# not) plays the part of an older release.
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
	conf "$REL" "$OTHER"
	mkdir -p "$T/backup/20200101-000000-files" "$T/backup/20200102-000000-files" "$T/backup/20200103-000000-emmc"
	touch "$T/backup/20200101-000000-files/RESTORE.txt" "$T/backup/20200103-000000-emmc/RESTORE.txt"
	inst third --force --no-arduq --keep 1 && pass "update" || fail "update"
	check "--keep: only the old finished update backup went" sh -c \
	    "cd $T/backup && [ ! -e 20200101-000000-files ] && [ -e 20200102-000000-files ] && [ -e 20200103-000000-emmc ]"
check "update: backup has /home" sh -c "zstd -dcq $(ls -d $T/backup/*-files | tail -1)/root.tar.zst | tar -xO ./home/file | grep -qx hello"
check "update: backup has /" sh -c "zstd -dcq $(ls -d $T/backup/*-files | tail -1)/root.tar.zst | tar -tf - | grep -qx ./etc/rc"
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
	board 'ls -d /var/unoq-old' >"$T/state"
	check "nothing saved is left" sh -c "! grep -qx /var/unoq-old $T/state" ;;
rollback)	# the new kernel does not start
	from ""; bad_release; mine
	conf "$T/rel" "$OTHER"
	inst log --no-arduq && fail "says it failed" || pass "says it failed"
	said "says so" 'as it was before' log
	as_before ;;
half)		# the cable is pulled with the new programs in place
	from ""; bad_release; mine
	conf "$T/rel" "$OTHER" '"die":"unpacked"'
	inst first --no-arduq
	board 'grep -c "bad release" /etc/profile; ls -1 /etc/hosts.new /usr/share/brandnew/file' | tr -d '\r' >"$T/state"
	check "it was half-way" sh -c "grep -qx 1 $T/state && grep -qx /etc/hosts.new $T/state"
	power_cut; power_on
	conf "$REL" "$SAME"
	inst log --no-arduq && pass "next run" || fail "next run"
	said "puts the old programs back" 'old programs are back' log
	as_before ;;
tried)		# the new kernel runs, but is not the default yet
	from ""
	conf "$REL" "$OTHER" '"die":"tried"'
	inst first --force --no-arduq
	conf "$REL" "$SAME"
	inst log --no-arduq && pass "next run" || fail "next run"
	said "finishes the update" 'is the default now' log
	board 'ls -d /var/unoq-old; echo; unoq-verify' | tr -d '\r' >"$T/state"
	check "done" sh -c "! grep -qx /var/unoq-old $T/state && grep -q ' 0 differ' $T/state" ;;
restore)
	from ""; mine
	conf "$REL" "$OTHER"
	inst first --force --no-arduq && pass "update" || fail "update"
	b=$(ls -d "$T"/backup/*-files)
	board 'echo changed >/home/file; rm /etc/hosts; echo x >/home/later; sync' >/dev/null
	inst log --restore "$b" --yes && pass "restore" || fail "restore"
	check "what was there is backed up" test "$(backups files)" = 2
	board 'cat /home/file /home/later; grep -x "# mine" /etc/hosts; ls -1 /var/unoq-esp.img /var/unoq.efi; mount; uname -v' | tr -d '\r' >"$T/state"
	check "files are back" sh -c "grep -qx hello $T/state && grep -qx '# mine' $T/state"
	check "later ones stay" grep -qx x "$T/state"
	check "nothing left behind" sh -c "! grep -q '^/var/unoq' $T/state"
	check "runs from the disk" grep -q '^/dev/vd0a on / ' "$T/state"
	printf x | dd of="$(ls "$b"/root.tar.*)" bs=1 seek=100000 conv=notrunc status=none
	inst bad --restore "$b" --yes && fail "a damaged backup is refused" || pass "a damaged backup is refused"
	said "and nothing changed" 'Nothing on the board was changed' bad ;;
esac
finish
