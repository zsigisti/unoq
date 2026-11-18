#!/bin/sh
# Build LibreSSL (libcrypto, libssl, libtls) from obj/mirror into
# obj/sysroot: headers into usr/include/openssl (tls.h into usr/include),
# static archives into usr/lib.  Needed by e.g. usr.bin/nc (-ltls -lssl
# -lcrypto).  Idempotent; run from anywhere after tools/build-userland.sh
# has made the sysroot and libc.
set -e
cd "$(dirname "$0")/.."; R=$(pwd)
B="python3 tools/bsdbuild.py"
M=obj/mirror/lib
I=obj/sysroot/usr/include
hdrs() {	# value of HDRS in an OpenBSD lib Makefile
	bmake -m "$R/tools/bsdmk" -C "$1" MACHINE=arm64 MACHINE_ARCH=aarch64 \
	    MACHINE_CPU=aarch64 -V '${HDRS}' 2>/dev/null
}
inst() {	# inst DESTDIR file...: install headers that changed
	d=$1; shift
	for f; do cmp -s "$f" "$d/${f##*/}" || install -m 444 "$f" "$d/"; done
}

[ -f obj/sysroot/usr/lib/libc.a ] || { echo "build the sysroot first" >&2; exit 1; }
mkdir -p $I/openssl

# libcrypto's obj_mac.h is generated (perl), and it is a public header;
# it must be installed before any libcrypto/libssl source is compiled.
# bsdbuild.py regenerates it (and obj_dat.h) via the Makefile's own rules.
G=obj/build/libcrypto/gen; O=$M/libcrypto/objects
mkdir -p $G
if [ ! -f $G/obj_mac.h ] || [ $O/objects.txt -nt $G/obj_mac.h ] ||
    [ $O/obj_mac.num -nt $G/obj_mac.h ]; then
	cp $O/obj_mac.num $G/obj_mac.num.tmp
	perl $O/objects.pl $O/objects.txt $G/obj_mac.num.tmp $G/obj_mac.h
fi
inst $I/openssl $(hdrs $M/libcrypto) $G/obj_mac.h
(cd $M/libssl && inst "$OLDPWD/$I/openssl" $(hdrs .))
(cd $M/libtls && inst "$OLDPWD/$I" $(hdrs .))

for l in libcrypto libssl libtls; do $B lib lib/$l; done
