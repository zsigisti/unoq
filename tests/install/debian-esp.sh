#!/bin/sh
# A boot partition like the board's, for where there is no copy of a real one
# (CI): Debian's systemd-boot and a loader.conf.
#   usage: tests/install/debian-esp.sh DIR
set -eu
deb=pool/main/s/systemd/systemd-boot-efi_257.13-1~deb13u1_arm64.deb
sum=0e4529d9a72b35c31f34151ef8a0df20f322cfef679f4f5439394e60505b91a2
t=$(mktemp -d); trap 'rm -rf "$t"' EXIT
# the archive drops old versions, the snapshots keep them
for u in https://deb.debian.org/debian https://snapshot.debian.org/archive/debian/20261201T000000Z; do
	curl -fsSL --retry 3 --max-time 60 "$u/$deb" -o "$t/deb" && break
done
echo "$sum  $t/deb" | sha256sum -c --quiet
mkdir "$t/x"
bsdtar -xOf "$t/deb" 'data.tar*' | bsdtar -xf - -C "$t/x"
mkdir -p "$1/EFI/systemd" "$1/EFI/BOOT" "$1/loader/entries"
efi=$(find "$t/x" -name systemd-bootaa64.efi)
cp "$efi" "$1/EFI/systemd/"
cp "$efi" "$1/EFI/BOOT/BOOTAA64.EFI"
printf 'title Arduino\nlinux /linux\n' >"$1/loader/entries/arduino.conf"
