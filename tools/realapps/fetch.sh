#!/bin/sh
# fetch.sh: sources, Debian 13 arm64 packages and the test data into $RA_WORK
set -e
H=$(cd "$(dirname "$0")" && pwd); mkdir -p "${RA_WORK:?set it to an empty work directory}"; cd "$RA_WORK"
mkdir -p dl src deb glibc data/w/i lxroot/ra
f() { [ -s dl/$1 ] || curl -fsSL -o dl/$1 $2; }
f sqlite.zip https://www.sqlite.org/2025/sqlite-amalgamation-3500400.zip
f sqlite-src.zip https://www.sqlite.org/2025/sqlite-src-3500400.zip
f lua.tgz https://www.lua.org/ftp/lua-5.4.8.tar.gz
f zstd.tgz https://github.com/facebook/zstd/releases/download/v1.5.7/zstd-1.5.7.tar.gz
f redis.tgz https://download.redis.io/releases/redis-7.2.10.tar.gz
f git.txz https://mirrors.edge.kernel.org/pub/software/scm/git/git-2.50.1.tar.xz
f dash.tgz http://gondor.apana.org.au/~herbert/dash/files/dash-0.5.12.tar.gz
f zlib.tgz https://github.com/madler/zlib/releases/download/v1.3.1/zlib-1.3.1.tar.gz
f tcc.tgz https://github.com/TinyCC/tinycc/archive/refs/heads/mob.tar.gz	# a branch: moves
f Packages.xz https://deb.debian.org/debian/dists/trixie/main/binary-arm64/Packages.xz
for p in libc6 libc6-dev linux-libc-dev libgcc-14-dev tar coreutils sed grep diffutils \
    findutils mount e2fsprogs libext2fs2t64 libcom-err2 libss2 libblkid1 libuuid1 libmount1 \
    libeconf0 libselinux1 libpcre2-8-0 libacl1 libattr1 libcap2 libgmp10 libssl3t64 libzstd1 zlib1g; do
	[ -s deb/$p.deb ] || curl -fsSL -o deb/$p.deb https://deb.debian.org/debian/$(xz -dc dl/Packages.xz |
	    awk -v p=$p '$1=="Package:"{k=$2==p} k&&$1=="Filename:"{print $2; exit}')
	case $p in libc6|*-dev) d=glibc;; *) d=lxroot;; esac
	bsdtar -xOf deb/$p.deb 'data.tar*' | bsdtar -xf - -C $d --exclude './usr/share' --exclude './etc'
done
cd src; for t in lua zstd redis dash zlib tcc; do tar xzf ../dl/$t.tgz; done; tar xJf ../dl/git.txz
unzip -qo ../dl/sqlite.zip; unzip -qo ../dl/sqlite-src.zip; cd ..
# preprocessed C for the compile test: the same input on both systems
T=src/tinycc-mob; printf '#define TCC_VERSION "mob"\n#define CONFIG_TCC_PREDEFS 1\n' > $T/config.h
(cd $T && cc -DC2STR conftest.c -o c2str && ./c2str include/tccdefs.h tccdefs_.h)
cc -O1 -w -DONE_SOURCE=1 -DTCC_TARGET_ARM64 -DCONFIG_TCC_SEMLOCK=0 -I$T $T/tcc.c -o hosttcc -lm -ldl -lpthread
G="-nostdinc -I$T/include -Iglibc/usr/include/aarch64-linux-gnu -Iglibc/usr/include"
for c in src/lua-5.4.8/src/*.c; do ./hosttcc $G -E -P $c -o data/w/i/$(basename $c); done
./hosttcc $G -E -P -DSQLITE_OMIT_LOAD_EXTENSION src/sqlite-amalgamation-3500400/sqlite3.c -o data/w/sqlite3i.c
cp -r src/redis-7.2.10 data/w/redis; cp src/sqlite-amalgamation-3500400/sqlite3.c data/w/; cp $H/cpu.lua data/w/
i=0; { echo "create table t(id integer primary key, k text, v int);create index tk on t(k);"
while [ $i -lt 1000 ]; do echo "insert into t(k,v) values('key$i',$i);"; i=$((i+1)); done
echo "select count(*) from t;"; } > data/w/ins.sql
(cd data && tar cf ../w.tar w); zstd -q -f -10 w.tar
