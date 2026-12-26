#!/bin/ksh
# OpenBSD packages on unoq: install them with pkg(8), then give each one a
# small real job whose answer is known.  Runs on the board (or in QEMU).
#	pkgtest.sh install [GROUP...]	install the packages of these groups
#	pkgtest.sh run [GROUP...]	run the jobs, "PASS name" / "FAIL name"
# groups: cli edit lang jit big net db media
PATH=/bin:/sbin:/usr/bin:/usr/sbin:/usr/local/bin:/usr/local/sbin
export PATH LC_ALL=en_US.UTF-8 TERM=vt100
ALL="cli edit lang jit big net db media"
cli="bash zsh fish git curl wget ripgrep fd fzf jq htop btop mc ncdu tree rsync-- socat gawk zstd gmake"
edit="nano vim-- neovim emacs--no_x11"
lang="python%3 py3-pip py3-numpy lua%5.4 ruby%3.4 php%8.4 tcc--"
jit="node luajit"
big="go gcc g++ jdk%21 erlang%28 elixir cmake ninja"
net="nginx-- redis mosquitto nmap iperf3 wireguard-tools caddy"
db="sqlite3 postgresql-server mariadb-server duckdb restic"
media="ffmpeg ImageMagick sox flac"
mode=$1; [ $# -gt 0 ] && shift
G=${*:-$ALL}

if [ "$mode" = install ]; then
	for g in $G; do eval "l=\"\$l \$$g\""; done
	# two branches without a % name: the newer one
	set -f; set -- $l; l=
	for p; do
		case $p in redis|fish)
			p=$(pkg search $p | grep "^$p-[0-9]" | sort -V | tail -1);;
		esac
		l="$l $p"
	done
	pkg install -I $l
	exit
fi
[ "$mode" = run ] || { sed -n 2,8p "$0"; exit 1; }

T=$(mktemp -d /tmp/pkgtest.XXXXXX) && cd $T || exit 1
export HOME=$T T
pass=0 fail=0
# t NAME EXPECTED COMMAND: EXPECTED (an extended regular expression) must be
# in the output, within LIMIT seconds
LIMIT=60
t() {
	timeout -k 5 $LIMIT sh -c "$3" > $T/out.$1 2>&1; rc=$?
	if grep -qE -- "$2" $T/out.$1; then
		pass=$((pass + 1)); echo "PASS $1"
	else
		fail=$((fail + 1)); echo "FAIL $1 (status $rc)"
		tail -${LINES_SHOWN:-6} $T/out.$1 | sed 's/^/    /'
	fi
}
free_port() { ! nc -z 127.0.0.1 $1 2>/dev/null; }
wait_port() { n=0; until nc -z 127.0.0.1 $1 2>/dev/null; do
	n=$((n+1)); [ $n -gt 100 ] && return 1; sleep 0.2; done; }

g_cli() {
	t bash '^3 9$' "bash -c 'a=(1 2 3); declare -A m=([x]=9); echo \${#a[@]} \${m[x]}'"
	t zsh '^3 2 1$' "zsh -c 'a=(1 2 3); echo \${(Oa)a}'"
	t fish '^2 b$' "fish -c 'set l a b; echo (count \$l) \$l[2]'"
	t git '^2$' "git init -q r && cd r && git config user.name t && git config user.email t@t && echo a>a && git add a && git commit -qm 1 && echo b>>a && git commit -qam 2 && git gc -q && git fsck && git clone -q . ../r2 && git -C ../r2 rev-list --count HEAD"
	t git-https 'refs/heads/master' "git ls-remote --heads https://github.com/openbsd/src master"
	t curl '^200 ' "curl -sS -o /dev/null -w '%{http_code} %{http_version}\n' https://www.openbsd.org/"
	t wget 'OpenBSD' "wget -qO- https://www.openbsd.org/ | head -20"
	t ripgrep '^1$' "rg -c '^root:' /etc/master.passwd"
	t fd 'pkg_add' "fd -t f pkg_add /usr/sbin"
	t fzf '^banana$' "printf 'apple\nbanana\n' | fzf -f bnn"
	t jq '^6$' "echo '{\"a\":[1,2,3]}' | jq '.a|add'"
	t htop 'PID.*USER|Mem' "(sleep 2; printf q) | TERM=vt220 script -c 'stty rows 30 columns 100; htop -d 5' /dev/null"
	t btop 'Tasks|cpu' "(sleep 3; printf q) | TERM=xterm-256color script -c 'stty rows 40 columns 120; btop --force-utf' /dev/null"
	t mc 'Midnight Commander 4' "mc --version"
	t ncdu 'dsize' "ncdu -o- /etc"
	t tree 'director' "tree /etc/rc.d"
	t rsync '^same$' "mkdir s; cp /etc/services s/; rsync -a s/ d/ && cmp s/services d/services && echo same"
	t socat '^HELLO$' "echo hello | socat - SYSTEM:'tr a-z A-Z'"
	t gawk '^5050$' "gawk 'BEGIN{for(i=1;i<=100;i++)s+=i; print s}'"
	t zstd '^same$' "zstd -T0 -qk /usr/lib/libc.so.104.0 -o z.zst && zstd -qdc z.zst | cmp - /usr/lib/libc.so.104.0 && echo same"
	t gmake '^built$' "printf 'all: a b\n\t@echo built\na b:\n\t@sleep 0.1\n' > Mk && gmake -s -j4 -f Mk"
}
g_edit() {
	t nano 'version 9' "nano --version"
	t vim '^second$' "printf 'first\nsecond\n' > v.txt; vim -es -u NONE -c 1d -c wq v.txt; cat v.txt"
	t neovim '^42$' "nvim --headless -u NONE -c 'lua print(6*7)' -c q; echo"
	t emacs '^120$' "emacs --batch --eval '(message \"%d\" (apply (function *) (number-sequence 1 5)))'"
}
g_lang() {
	t python '^20 .*ok$' "python3 -c '
import threading, ssl, sqlite3, ctypes, subprocess, hashlib, asyncio
l=[]
ts=[threading.Thread(target=lambda i=i: l.append(i)) for i in range(20)]
[x.start() for x in ts]; [x.join() for x in ts]
async def f(): await asyncio.sleep(0.01); return \"ok\"
print(len(l), ctypes.CDLL(None).getpid()>0, asyncio.run(f()))'"
	t python-mp '^285$' "python3 -c '
import multiprocessing as m
def f(x): return x*x
if __name__==\"__main__\":
    m.set_start_method(\"fork\")
    with m.Pool(4) as p: print(sum(p.map(f, range(10))))'"
	t pip 'Successfully installed' "python3 -m venv ve && ve/bin/pip install -q --disable-pip-version-check -v requests | tail -3 && ve/bin/python -c 'import requests; print(requests.get(\"https://www.openbsd.org\").status_code)'"
	t numpy '^\[2\. 3\.\]' "python3 -c 'import numpy as n; print(n.linalg.solve(n.array([[3.,1.],[1.,2.]]), n.array([9.,8.])))'"
	t lua '^1024' "lua54 -e 'print(2^10//1|0)'"
	t ruby '^\[1, 4, 9\]$' "ruby34 -e 'require \"json\"; require \"openssl\"; p [1,2,3].map{|x| Thread.new{x*x}.value}'"
	t php '^\[1,2\]$' "php-8.4 -r 'echo json_encode([1,2]),\"\n\";'"
	t tcc '^tcc 7$' "printf 'int printf(const char*,...); int main(void){printf(\"tcc %%d\\\\n\",3+4);return 0;}' > t.c && tcc -run t.c"
}
g_jit() {
	t luajit '^49995000$' "luajit -e 'local s=0 for i=1,9999 do s=s+i end print(s)'"
	t node '^{"sum":499999500000,"w":7}$' "cat > n.js <<'J'
const {Worker,isMainThread,parentPort}=require('worker_threads');
if(isMainThread){let s=0;for(let i=0;i<1e6;i++)s+=i;
 new Worker(__filename).on('message',w=>console.log(JSON.stringify({sum:s,w})));}
else parentPort.postMessage(7);
J
node n.js"
	t node-http '^200 hi$' "cat > h.js <<'J'
const h=require('http');const s=h.createServer((q,r)=>r.end('hi')).listen(0,async()=>{
 const r=await fetch('http://127.0.0.1:'+s.address().port);console.log(r.status,await r.text());process.exit(0)});
J
node h.js"
	t npm '"name": "leftpad-test"' "mkdir n; cd n; npm init -y >/dev/null; sed -i 's/\"name\": \"n\"/\"name\": \"leftpad-test\"/' package.json; npm install --no-audit --no-fund left-pad >/dev/null 2>&1; ls node_modules/left-pad/index.js && cat package.json"
}
g_big() {
	LIMIT=180
	t go '^go 5050$' "mkdir g; cd g; cat > m.go <<'J'
package main
import (\"fmt\"; \"sync\")
func main(){ var m sync.Mutex; var w sync.WaitGroup; s:=0
 for i:=1;i<=100;i++ { w.Add(1); go func(){ m.Lock(); s+=i; m.Unlock(); w.Done() }() }
 w.Wait(); fmt.Println(\"go\", s) }
J
GOFLAGS=-mod=mod go run m.go"
	[ -f /usr/include/stdio.h ] && {
	cat > c.c <<'J'
#include <stdio.h>
int main(void) { printf("%s %d\n", __VERSION__[0] == 'O' ? "cc" : "gcc", 42); return 0; }
J
	cat > p.cc <<'J'
#include <iostream>
#include <numeric>
#include <stdexcept>
#include <thread>
#include <vector>
int main() {
	std::vector<int> v{1, 2, 3}; int s = 0;
	std::thread t([&] { s = std::accumulate(v.begin(), v.end(), 0); }); t.join();
	try { throw std::runtime_error("x"); } catch (std::exception &e) { s += *e.what() == 'x'; }
	std::cout << "sum " << s << std::endl;
}
J
	mkdir cm; cat > cm/CMakeLists.txt <<'J'
cmake_minimum_required(VERSION 3.10)
project(x C CXX)
add_executable(x ../c.c)
add_executable(y ../p.cc)
find_package(Threads REQUIRED)
target_link_libraries(y Threads::Threads)
J
	t cc '^cc 42$' "cc -O2 -o c c.c && ./c"
	t cc-static '^cc 42$' "cc -O2 -static -o cs c.c && ./cs"
	t ar '^cc 42$' "cc -Dmain=lm -c -o l.o c.c && ar rcs libl.a l.o && ranlib libl.a && echo 'int lm(void); int main(void) { return lm(); }' > lm.c && cc -o lm lm.c -L. -ll && strip lm && ./lm"
	t c++ '^sum 7$' "c++ -O2 -o p p.cc -lpthread && ./p"
	t gcc '^gcc 42$' "egcc -O2 -o e c.c && ./e"
	t g++ '^sum 7$' "eg++ -O2 -o ep p.cc -lpthread && ./ep"
	t cmake '^sum 7$' "cmake -G Ninja -S cm -B b >/dev/null && ninja -C b >/dev/null && b/x && b/y"
	}
	t java '^java 332833500$' "cat > J.java <<'J'
import java.util.stream.*;
public class J{public static void main(String[] a){System.out.println(\"java \"+IntStream.range(0,1000).parallel().mapToLong(i->(long)i*i).sum());}}
J
/usr/local/jdk-21/bin/java J.java"
	t erlang '^55$' "erl28 -noshell -eval 'P=self(),[spawn(fun()->P!X end)||X<-lists:seq(1,10)],io:format(\"~p~n\",[lists:sum([receive Y->Y end||_<-lists:seq(1,10)])]),halt().'"
	t elixir '^30$' "elixir -e '1..4 |> Task.async_stream(&(&1*&1)) |> Enum.map(&elem(&1,1)) |> Enum.sum() |> IO.puts'"
	LIMIT=60
}
g_net() {
	t nginx '^nginx says hi$' "mkdir w; echo 'nginx says hi' > w/i.html; chmod 755 $T; printf 'worker_processes 2; pid $T/ng.pid; error_log $T/ng.log; events{} http{ access_log off; server{ listen 127.0.0.1:8099; root $T/w; } }' > ng.conf; nginx -u -c $T/ng.conf; sleep 1; ftp -Vo- http://127.0.0.1:8099/i.html; kill \$(cat ng.pid)"
	t redis '^bar$' "redis-server --port 6399 --daemonize yes --dir $T --save '' >/dev/null; sleep 1; redis-cli -p 6399 set foo bar >/dev/null; redis-cli -p 6399 get foo; redis-cli -p 6399 shutdown nosave"
	t mosquitto '^21C$' "printf 'listener 1899 127.0.0.1\nallow_anonymous true\n' > mq.conf; mosquitto -c mq.conf & p=\$!; sleep 1; mosquitto_sub -p 1899 -t temp -C 1 & s=\$!; sleep 1; mosquitto_pub -p 1899 -t temp -m 21C; wait \$s; kill \$p"
	t nmap '22/tcp +open' "nmap -Pn -sT -p 22 127.0.0.1"
	t iperf3 'receiver' "iperf3 -s -p 5299 -1 >/dev/null & sleep 1; iperf3 -c 127.0.0.1 -p 5299 -t 2"
	t wg '^[A-Za-z0-9+/]{43}=$' "wg genkey | wg pubkey"
	t caddy '^caddy hi$' "caddy respond --listen 127.0.0.1:8098 'caddy hi' >/dev/null 2>&1 & sleep 3; ftp -Vo- http://127.0.0.1:8098/; echo; kill %1"
}
g_db() {
	t sqlite3 '^500500$' "sqlite3 a.db 'create table t(x); insert into t select value from generate_series(1,1000); select sum(x) from t'"
	LIMIT=120
	t postgres '^5050$' "install -d -o _postgresql $T/pg && chmod 755 $T && cd / && su -m _postgresql -c 'export HOME=$T/pg; initdb -D $T/pg/d -A trust >/dev/null && pg_ctl -w -D $T/pg/d -o \"-p 5499 -k $T/pg\" -l $T/pg/log start >/dev/null && psql -h $T/pg -p 5499 postgres -Atc \"select sum(x) from generate_series(1,100) x\"; pg_ctl -D $T/pg/d -m fast stop >/dev/null'"
	t mariadb '^3$' "install -d -o _mysql $T/my && chmod 755 $T && mariadb-install-db --user=_mysql --datadir=$T/my --auth-root-authentication-method=normal >/dev/null 2>&1; /usr/local/libexec/mariadbd --no-defaults --user=_mysql --datadir=$T/my --socket=$T/my/s --skip-networking > $T/my.log 2>&1 & n=0; until mariadb-admin --socket=$T/my/s ping >/dev/null 2>&1 || [ \$n -gt 60 ]; do sleep 1; n=\$((n+1)); done; mariadb --socket=$T/my/s -Ne 'create database d; create table d.t(x int) engine=innodb; insert into d.t values (1),(2),(3); select count(*) from d.t'; mariadb-admin --socket=$T/my/s shutdown; tail -3 $T/my.log"
	t duckdb '4950' "duckdb -csv -c 'select sum(i) from range(100) t(i)'"
	t restic 'no errors were found' "export RESTIC_PASSWORD=x; restic init -q -r rr && restic backup -q -r rr /etc/services && restic check -r rr"
	LIMIT=60
}
g_media() {
	t sox 'Length .*1\.0' "sox -n -r 44100 a.wav synth 1 sine 440 && sox a.wav -n stat"
	t flac '^same$' "sox -n -b 16 b.wav synth 1 sine 440; flac -s b.wav -o b.flac && flac -s -d b.flac -o c.wav && cmp b.wav c.wav && echo same"
	t ffmpeg 'Video: h264.*320x240' "ffmpeg -loglevel error -f lavfi -i testsrc=d=2:s=320x240:r=10 -c:v libx264 -y v.mp4 && ffprobe v.mp4"
	t magick '^40x30$' "convert -size 80x60 gradient:red-blue -resize 50% i.png && identify -format '%wx%h\n' i.png"
}
for g in $G; do g_$g; done
echo "pkgtest: $pass passed, $fail failed"
cd /; [ -n "$KEEP" ] && echo "kept $T" || rm -rf "$T"
[ $fail -eq 0 ]
