# smoke.sh [dir]: run the programs that use pledge(2) in the ways they are
# used, and report those the kernel had to kill.  Root; no network needed.
# "x NAME cmd": a program that dies of a signal is a failure, its status is
# otherwise its own business.
D=${1:-/tmp}/smoke; rm -rf $D; mkdir -p $D && cd $D || exit 1
bad=0; n=0
x() { n=$((n+1)); "$@" > out 2>&1 < in; r=$?; [ $r -le 128 ] || [ $r -gt 160 ] || { bad=$((bad+1)); echo "FAIL $r: $*"; tail -2 out; }; }
printf 'b 2\na 1\nc 3\na 1\n' > in; cp in f; echo other > g; mkdir d; echo x > d/h
dmesg > before
x cat f; x cat -n f; x chmod 644 f; x chown root:wheel f; x chgrp wheel f; x cp f f2; x cp -R d d2; x cp -p f f3; x date; x date +%s; x dd if=f of=f4 bs=2 count=3
x df; x df -h /; x echo hi; x expr 1 + 2; x kill -l; x kill -0 $$; x sh -c 'echo $PPID; cat f | cat'; x ksh -c 'set -o; ulimit -a; cd d; pwd'
x ln f l; x ln -s f sl; x ls; x ls -laR .; x ls -ln /dev; x ls -lT f; x md5 f; x sha256 f; x cksum f; x sha256 -C in f; x mkdir -p p/q/r; x rmdir p/q/r
x mv f4 f5; x mv f5 d/; x pax -wf a.pax f d; x pax -rf a.pax -s,^,z,; x tar cf a.tar f d; x tar tvf a.tar; x tar xf a.tar; x tar czf a.tgz f d; x tar xzf a.tgz; x sh -c 'echo f | cpio -o > a.cpio'; x sh -c 'cpio -it < a.cpio'
x ps; x ps aux; x ps -axo pid,command; x pwd; x rm f2; x rm -rf d2; x sleep 0; x sleep .1; x stty; x stty -a; x sync; x test -f f
x dmesg; x dmesg -s; x sysctl hw; x sysctl kern.version; x sysctl -a; x mount; x route -n show; x route -n get 127.0.0.1; x ifconfig; x ifconfig lo0; x ping -c 1 -w 1 127.0.0.1; x ping6 -c 1 -w 1 ::1
x arp -an; x netstat -an; x netstat -rn; x netstat -s; x netstat -i; x netstat -m; x sh -c 'disklabel vd0 || disklabel sd0'; x sh -c 'fdisk vd0 || fdisk sd0'; x mknod n0 c 2 2; x mknod n1 p
x basename /a/b; x dirname /a/b; x clear; x cmp f in; x cmp f g; x compress -c f; x gzip -k f; x gunzip -c f.gz; x gzcat f.gz; x zcat f.gz; x gzip -l f.gz; x gzip -t f.gz; x gzip -d f.gz
x cut -d' ' -f1 f; x diff f g; x diff -u f g; x diff -r d .; x du -s .; x env; x env A=1 env; x false; x true; x find . -type f; x find . -name f -exec ls {} +; x find . -newer f -delete; echo x > g
x grep a f; x grep -r a .; x grep -c zz f; x head -1 f; x hexdump -C f; x id; x id -u root; x id nobody; x ipcs; x ipcs -a; x less f; x more f; x login -f nosuchuser; x nice -n 5 true; x printf '%d\n' 3
x readlink sl; x readlink -f sl; x script -c true ts; x sed s/a/b/ f; cp f fi; x sed -i s/a/b/ fi; x seq 3; x sort f; x sort -u -k2 -n f; x sort -o fs f; x stat f; x stat -f %z f; x su root -c true; x su -m root -c id
x tail -1 f; x tail -n +2 f; x tee t1 t2; x sh -c 'time true'; x top -b -d 1; x top -bn 3; x vmstat; x vmstat -i; x vmstat -s; x vmstat -f; x waitstat; x waitstat true; x touch t; x touch -d 2026-01-02T03:04:05Z t; x tput cols; x tr a b; x uname -a; x uniq f; x uniq -c f; x awk '{n+=$2} END {print n}' f; x awk -F: '{print $1}' /etc/group; x sh -c 'sleep 30 & sleep .1; pgrep -x sleep && pkill -x sleep; wait'; x pgrep -lf sh; x logger -p auth.info smoke; x newsyslog -v; x crontab -l; x sh -c "echo 0 0 1 1 '*' true | crontab -"; x crontab -l; x crontab -r; x uptime; x w; x who; x wc f; x wc -l f d/h
x sh -c 'uuencode f f > f.uu'; x uudecode -o fu f.uu; x sh -c 'b64encode f f > f.b'; x b64decode -o fb f.b; x which ls; x xargs echo; x xargs -n1 -P2 echo; x sh -c 'yes | head -1'
x ssh -V; x ssh-keygen -q -t ed25519 -N '' -f k; x ssh-keygen -l -f k; x ssh -o BatchMode=yes -o ConnectTimeout=2 127.0.0.1 true; x scp -o BatchMode=yes f 127.0.0.1:/tmp/; x sshd -t; x ntpd -n; x ntpctl -s all
x sh -c 'nc -l 127.0.0.1 4477 > n1.out & sleep .3; echo hi | nc -N 127.0.0.1 4477; wait; grep hi n1.out'; x sh -c 'nc -lU s1 > n2.out & sleep .3; echo hi | nc -NU s1; wait'; x sh -c 'nc -ul 127.0.0.1 4478 > /dev/null & sleep .2; echo u | nc -u -w 1 127.0.0.1 4478; kill $!'
x sh -c 'tcpdump -ni lo0 -c 2 & sleep .7; ping -c 3 -i .2 127.0.0.1; wait'; x tcpdump -D; x ktrace -f kt ls; x kdump -f kt; x ktrace -i -f kt2 sh -c 'ls; id'; x kdump -f kt2
x tmux -L smoke -f /dev/null new-session -d 'sleep 2'; x tmux -L smoke list-sessions; x tmux -L smoke kill-server; x sh -c 'printf "ihello\033:wq\r" | TERM=vt100 vi vf'; x sh -c 'printf "\030\003" | TERM=vt100 mg f'
x dhcpleasectl; x gpioctl -l; x pwd_mkdb -c /etc/master.passwd; x mkfifo ff; x volume; x play nosuch; x ed2 ; x newfs -N vd0c; x dumpfs /dev/rvd0c; x fsck_ffs -fn /dev/rvd0c; x emmcctl; x kmemstat
rm -f before.d; dmesg | grep 'pledge "' | sed 's/^\[[^]]*\] //' | sort | uniq -c
cd /; rm -rf $D; echo "smoke: $n commands ran, $bad failed"
