# bench.sh <bindir> <workdir> <w.tar.zst> <disk|ram>: real programs, same script
# on unoq and Linux.  Run by dash on both.  Results: "RT name ms ms ms", "RV name value".
B=$1; D=$2; A=$3; M=$4
export PATH=$B:$PATH HOME=$D TMPDIR=$D GIT_CONFIG_NOSYSTEM=1
cd $D || exit 1
N=3
ck() { [ "$1" = "$2" ] && echo "CK $3 ok" || echo "CK $3 WRONG: got '$1' want '$2'"; }
rt zstd-unpack 1 zstd -qdf $A -o $D/w.tar
rt untar 1 tar xf w.tar
cd w
printf '[user]\n name=b\n email=b@b\n[gc]\n auto=0\n[init]\n defaultBranch=m\n[safe]\n directory=*\n' > $HOME/.gitconfig
if [ $M = ram ]; then
	rt lua-cpu $N lua cpu.lua
	rt zstd-3-1thread $N zstd -qf -3 -T1 ../w.tar -o ../w.z1
	rt zstd-10-4threads $N zstd -qf -10 -T4 ../w.tar -o ../w.z4
	rt zstd-decompress $N zstd -qdf ../w.z1 -o ../w.out
	cmp ../w.tar ../w.out && echo CK zstd ok
fi
# a shell script that starts programs, like a configure script
cat > many.sh <<'E'
i=0; while [ $i -lt 500 ]; do lua -v >/dev/null; x=$(echo $i); i=$((i+1)); done
E
rt script-500-programs $N dash many.sh
# compile a project: 1 at a time, then 4 at a time
cat > mk.sh <<'E'
rm -f o/*; mkdir -p o; n=0
for r in 1 2 3; do for f in i/*.c; do b=${f#i/}; tcc -nostdinc -c $f -o o/$r$b.o & n=$((n+1)); [ $((n % $1)) = 0 ] && wait; done; done; wait
E
rt build-lua-x3-1job $N dash mk.sh 1
rt build-lua-x3-4jobs $N dash mk.sh 4
ck "$(ls o | wc -l | tr -d ' ')" 102 build
rt compile-sqlite $N tcc -nostdinc -c sqlite3i.c -o s.o
# git on the redis source tree
cd redis
gitup() { rm -rf .git; git init -q . && git add -A && git commit -qm one; }
echo "rm -rf .git; git init -q . && git add -A && git commit -qm one" > ../ga.sh
rt git-add-commit $N dash ../ga.sh
rt git-status 5 git status --short
echo 'rm -rf ../c; git clone -q --no-local . ../c' > ../gc.sh
rt git-clone $N dash ../gc.sh
rt git-gc 1 git gc -q
ck "$(git -C ../c rev-parse HEAD)" "$(git rev-parse HEAD)" git-clone
ck "$(git status --short | wc -l | tr -d ' ')" 0 git-status
rt grep-tree $N git grep -c redisCommand
cd ..
rm -rf c
# sqlite
echo 'rm -f t.db t.db-journal; speedtest1 --size 20 t.db' > sp.sh
rt sqlite-speedtest $N dash sp.sh
ck "$(sqlite3 t.db 'pragma integrity_check')" ok sqlite
echo 'rm -f i.db; sqlite3 i.db < ins.sql' > in.sh
rt sqlite-1000-inserts $N dash in.sh
ck "$(sqlite3 i.db 'select count(*) from t')" 1000 sqlite-ins
if [ $M = disk ]; then
	echo 'rm -rf u; mkdir u; cd u; tar xf ../../w.tar; sync' > un.sh
	rt untar-sync $N dash un.sh
	echo 'rm -rf u; sync' > ur.sh
	rt remove-tree 1 dash ur.sh
	exit 0
fi
# redis over loopback TCP
redis-server --port 7777 --bind 127.0.0.1 --save '' --dir $D --daemonize yes >/dev/null
sleep 1
rb() { n=$1; shift; for k in 1 2 3; do redis-benchmark -p 7777 --csv "$@" 2>/dev/null | grep -v '^"test"' | cut -d, -f1,2,5,7 | sed "s/^/RB $n /"; done; }
rb plain -t set,get,lpush,lrange_100 -n 40000 -c 50
rb pipe16 -t set,get -n 200000 -c 50 -P 16
redis-benchmark -p 7777 -q -t set -r 1000000 -n 300000 -d 512 -P 32 >/dev/null 2>&1
for k in 1 2 3; do
	redis-cli -p 7777 bgsave >/dev/null
	while redis-cli -p 7777 info persistence | grep -q bgsave_in_progress:1; do sleep 1; done
	echo "RV redis-fork-us $(redis-cli -p 7777 info stats | grep latest_fork | tr -d '\r' | cut -d: -f2)"
done
redis-cli -p 7777 info memory | grep used_memory_rss_human | tr -d '\r'
redis-cli -p 7777 info persistence | grep last_bgsave_status | tr -d '\r'
redis-cli -p 7777 shutdown nosave 2>/dev/null
echo BENCHDONE
