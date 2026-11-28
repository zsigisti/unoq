#!/bin/sh
# gen-kdump.sh: called by tools/build-userland.sh (extra_ktrace)
# gen-kdump.sh KDUMPDIR INCLUDEDIR OUTDIR: kdump's generated sources
K=$1; I=$2; O=$3
sh $K/mksubr $I > $O/kdump_subr.c || exit 1
hs=
for h in net/bpf.h net/if_ppp.h net/if_pppoe.h net/if_trunk.h net/if_tun.h \
    net/if_wg.h net/pfvar.h net/pipex.h net80211/ieee80211_ioctl.h \
    netinet6/in6_var.h sys/ataio.h sys/audioio.h sys/cdio.h sys/chio.h \
    sys/dkio.h sys/filio.h sys/gpio.h sys/ioctl.h sys/kcov.h sys/memrange.h \
    sys/mtio.h sys/pciio.h sys/radioio.h sys/scsiio.h sys/sockio.h \
    sys/syslog.h sys/tty.h sys/videoio.h dev/biovar.h dev/usb/usb.h \
    dev/wscons/wsconsio.h miscfs/fuse/fusefs.h dev/vndioctl.h; do
	if [ -f $I/$h ]; then hs="$hs $I/$h"; else echo "gen-kdump: no $h" >&2; fi
done
CC="clang --target=aarch64-unknown-openbsd -nostdinc -isystem $I -D__OpenBSD__" \
    sh $K/mkioctls $hs > $O/ioctl.c
# keep only the includes this sysroot has (no ppp, tun, wscons ... here)
awk -v I="$I" '/^#include </ { h = $2; gsub(/[<>]/, "", h);
	if (system("test -f " I "/" h) != 0) next } { print }' $O/ioctl.c > $O/ioctl.c.tmp &&
    mv $O/ioctl.c.tmp $O/ioctl.c
# unoq's own ioctls (GPIOPINBATCH) are picked up from the headers; make
# sure their header is included too
grep -q '^#include <sys/gpio.h>' $O/ioctl.c ||
    sed -i '0,/^#include <sys\/types.h>/s//&\n#include <sys\/gpio.h>/' $O/ioctl.c
