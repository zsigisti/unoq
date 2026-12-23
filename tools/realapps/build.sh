#!/bin/sh
# build.sh unoq|linux: every program from the same source, clang and flags
set -e
H=$(cd "$(dirname "$0")" && pwd); cd "${RA_WORK:?the directory fetch.sh filled}"; T=$1; W=$PWD; O=$W/out/$T; B=$W/bld/$T
case $T in unoq) CC=$H/../xcc; S=OpenBSD;; linux) CC=$H/lxcc; S=Linux;; esac
mkdir -p $O $B; F="-O2"; AR=llvm-ar; LM="-lm -lpthread"; J=-j5
step() { echo "== $T $1"; }
# they are static: a newer libc means building them again
LC=$H/../../obj/sysroot/usr/lib/libc.a
want() { [ ! -f $O/$1 ] || { [ $T = unoq ] && [ $LC -nt $O/$1 ]; }; }
want zlib.a && { step zlib; cd src/zlib-1.3.1; for f in adler32 crc32 deflate infback inffast inflate inftrees trees zutil compress uncompr gzclose gzlib gzread gzwrite; do $CC $F -D_LARGEFILE64_SOURCE=1 -DHAVE_UNISTD_H -c $f.c -o $B/z_$f.o; done; $AR rcs $O/zlib.a $B/z_*.o; cd $W; }
want lua && { step lua; cd src/lua-5.4.8/src; $CC $F -DLUA_USE_POSIX $(ls *.c | grep -v luac.c) -o $O/lua $LM; cd $W; }
want speedtest1 && { step sqlite; $CC $F -DSQLITE_THREADSAFE=1 -DSQLITE_ENABLE_RTREE -DSQLITE_OMIT_LOAD_EXTENSION -Isrc/sqlite-amalgamation-3500400 src/sqlite-amalgamation-3500400/sqlite3.c -c -o $B/sqlite3.o; $CC $F -DSQLITE_ENABLE_RTREE -Isrc/sqlite-amalgamation-3500400 src/sqlite-src-3500400/test/speedtest1.c $B/sqlite3.o -o $O/speedtest1 $LM; $CC $F -DSQLITE_OMIT_LOAD_EXTENSION -DSQLITE_THREADSAFE=1 -DSQLITE_ENABLE_RTREE -Isrc/sqlite-amalgamation-3500400 src/sqlite-amalgamation-3500400/shell.c $B/sqlite3.o -o $O/sqlite3 $LM; }
want zstd && { step zstd; cd src/zstd-1.5.7; $CC $F -DZSTD_MULTITHREAD -DZSTD_DISABLE_ASM -DZSTD_LEGACY_SUPPORT=0 -DZSTD_NODICT -Ilib -Ilib/common $(ls lib/common/*.c lib/compress/*.c lib/decompress/*.c lib/dictBuilder/*.c programs/*.c) -o $O/zstd $LM; cd $W; }
want tcc && { step tcc; cd src/tinycc-mob; printf '#define TCC_VERSION "mob"\n#define CONFIG_TCC_PREDEFS 1\n' > config.h; [ -f tccdefs_.h ] || { cc -DC2STR conftest.c -o /tmp/c2str.$$ && /tmp/c2str.$$ include/tccdefs.h tccdefs_.h; rm -f /tmp/c2str.$$; }; $CC $F -DONE_SOURCE=1 -DTCC_TARGET_ARM64 -DCONFIG_TCC_STATIC -DCONFIG_TCC_SEMLOCK=0 -I. tcc.c -o $O/tcc $LM; cd $W; }
want dash && { step dash; rm -rf $B/dash; cp -r src/dash-0.5.12 $B/dash; cd $B/dash; touch aclocal.m4; sleep 1; touch configure config.h.in $(find . -name Makefile.in); ./configure --host=aarch64-unknown-$(echo $S | tr A-Z a-z) CC="$CC" CC_FOR_BUILD=cc CFLAGS="$F" > cfg.log 2>&1; make $J > mk.log 2>&1; cp src/dash $O/dash; cd $W; }
want redis-server && { step redis; rm -rf $B/redis; cp -r src/redis-7.2.10 $B/redis; cd $B/redis/src; make $J uname_S=$S uname_M=aarch64 CC="$CC" AR=$AR RANLIB=llvm-ranlib MALLOC=libc BUILD_TLS=no USE_SYSTEMD=no OPTIMIZATION="$F" REDIS_LDFLAGS= redis-server redis-benchmark redis-cli > ../mk.log 2>&1; cp redis-server redis-benchmark redis-cli $O/; cd $W; }
want git && { step git; rm -rf $B/git; cp -r src/git-2.50.1 $B/git; cd $B/git; mkdir -p z/lib z/include; cp $O/zlib.a z/lib/libz.a; cp $W/src/zlib-1.3.1/z*.h z/include; make $J uname_S=$S uname_M=aarch64 uname_R=7.8 CC="$CC" AR=$AR CFLAGS="$F" ZLIB_PATH=$PWD/z NO_OPENSSL=1 NO_CURL=1 NO_EXPAT=1 NO_GETTEXT=1 NO_TCLTK=1 NO_PERL=1 NO_PYTHON=1 NO_ICONV=1 NO_REGEX=1 NO_INSTALL_HARDLINKS=1 OPENSSL_SHA1= git > mk.log 2>&1; cp git $O/git; cd $W; }
want rt && $CC $F $H/rt.c -o $O/rt
want lend && $CC $F -D_GNU_SOURCE $H/lend.c -o $O/lend
# DEBUG=1 keeps the symbols, for tools/kprof.py
[ -n "$DEBUG" ] || for f in $O/*; do case $f in *.a) ;; *) llvm-strip $f;; esac; done
echo "$T done"; ls $O | tr '\n' ' '
