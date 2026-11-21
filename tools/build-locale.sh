#!/bin/sh
# The UTF-8 ctype table (/usr/share/locale/UTF-8/LC_CTYPE): OpenBSD's libc
# loads it for any *.UTF-8 locale, and tmux refuses to start without it.
# mklocale is built for the host; its output is byte-order independent.
#   usage: tools/build-locale.sh <root>
set -e
cd "$(dirname "$0")/.."
S=$(cd contrib/openbsd && pwd)
R=$1
D=obj/build/mklocale
mkdir -p $D/locale
if [ ! -x $D/mklocale ]; then
	cp $S/usr.bin/mklocale/yacc.y $S/usr.bin/mklocale/lex.l \
	    $S/usr.bin/mklocale/ldef.h $D/
	cp $S/lib/libc/locale/runetype.h $S/lib/libc/include/ctype_private.h \
	    $D/locale/
	(cd $D && bison -y -d -o yacc.c yacc.y && flex -o lex.c lex.l &&
	    cc -w -I. -Ilocale -D__BEGIN_HIDDEN_DECLS= -D__END_HIDDEN_DECLS= \
	    -D'__packed=__attribute__((__packed__))' -D'pledge(a,b)=0' \
	    -o mklocale yacc.c lex.c)
fi
mkdir -p $R/usr/share/locale/UTF-8
$D/mklocale -o $R/usr/share/locale/UTF-8/LC_CTYPE \
    $S/share/locale/ctype/en_US.UTF-8.src
