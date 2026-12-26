#!/bin/sh
# Hook a relay into the fracture edge (fracture-a) as an exit lane.
#
#   fracture-import.sh N            print the plan for relay N (1-9)
#   fracture-import.sh N --apply    do it on fracture-a (backups first)
#
# What relay N gets on the edge:
#   wgrN       its own WireGuard interface (a peer that owns 0.0.0.0/0
#              can't share one), UDP 51830+N, 10.50.N.1/30 <-> 10.50.N.2,
#              Table=off; traffic *from* 10.50.N.1 routes into the tunnel
#              (ip rule, table 5100+N)
#   rsocksN    microsocks on 10.40.0.1:1082+N (for wg1 peers: VPN clients,
#              datasaver), sending out from 10.50.N.1, so through the relay
# The edge's private key is made on the edge and never leaves it.  The
# relay's key is made on the relay (relayctl init); give this script its
# public key when it asks.  OCI must allow UDP 51830+N in (security list):
# that part is a console change this script can't make.
set -e
n=$1
case $n in [1-9]) ;; *) sed -n '2,17p' "$0" | sed 's/^# \{0,1\}//'; exit 1;; esac
EDGE=${EDGE:-fracture-a}
EDGE_IP=${EDGE_IP:-$(ssh -G "$EDGE" | sed -n 's/^hostname //p')}
port=$((51830 + n)) socks=$((1082 + n)) table=$((5100 + n))
ifn=wgr$n net=10.50.$n

cat <<EOF
relay $n on $EDGE:
  $ifn          $net.1/30, UDP $port, peer $net.2 owns 0.0.0.0/0
  route         from $net.1 -> table $table -> $ifn
  rsocks$n      10.40.0.1:$socks -> out via $net.1 (the relay's IP)
  firewall      INPUT udp/$port; rsocks uid may not reach private ranges
  OCI           allow UDP $port in from 0.0.0.0/0 (do this in the console)
EOF
[ "$2" = --apply ] || { echo "(dry run: add --apply to change $EDGE)"; exit 0; }

printf 'relay public key (relayctl pubkey on the box): '
read -r rpub
[ ${#rpub} -eq 44 ] || { echo "that's not a WireGuard key" >&2; exit 1; }

epub=$(ssh "$EDGE" "sudo -n sh -s" <<EOF
set -e
ts=\$(date +%s)
cd /etc/wireguard
[ -e $ifn.conf ] && cp -p $ifn.conf $ifn.conf.bak.\$ts
umask 077
[ -s $ifn.key ] || wg genkey > $ifn.key
cat > $ifn.conf <<EOT
# relay $n (unoq relay profile), made by fracture-import.sh
[Interface]
Address = $net.1/30
ListenPort = $port
PostUp = wg set %i private-key /etc/wireguard/$ifn.key
Table = off
PostUp = ip rule add from $net.1 table $table priority $table
PostUp = ip route add default dev %i table $table
PostUp = iptables -I INPUT -p udp --dport $port -j ACCEPT
PostDown = ip rule del from $net.1 table $table priority $table
PostDown = iptables -D INPUT -p udp --dport $port -j ACCEPT

[Peer]
PublicKey = $rpub
AllowedIPs = 0.0.0.0/0
EOT
# the SOCKS lane: like wsocks, its own user, no private destinations
id rsocks >/dev/null 2>&1 || useradd -r -s /usr/sbin/nologin -d /nonexistent rsocks
cat > /etc/systemd/system/rsocks$n.service <<EOT
[Unit]
Description=SOCKS5 exit lane through relay $n
After=wg-quick@$ifn.service wg-quick@wg1.service
BindsTo=wg-quick@$ifn.service

[Service]
User=rsocks
ExecStart=/usr/bin/microsocks -i 10.40.0.1 -p $socks -b $net.1
Restart=on-failure
NoNewPrivileges=yes

[Install]
WantedBy=multi-user.target
EOT
uid=\$(id -u rsocks)
for c in "-A OUTPUT -m owner --uid-owner \$uid -m state --state ESTABLISHED,RELATED -j ACCEPT" \
    "-A OUTPUT -m owner --uid-owner \$uid -d 10.0.0.0/8 -j REJECT" \
    "-A OUTPUT -m owner --uid-owner \$uid -d 172.16.0.0/12 -j REJECT" \
    "-A OUTPUT -m owner --uid-owner \$uid -d 192.168.0.0/16 -j REJECT" \
    "-A OUTPUT -m owner --uid-owner \$uid -d 169.254.0.0/16 -j REJECT" \
    "-A OUTPUT -m owner --uid-owner \$uid -d 100.64.0.0/10 -j REJECT" \
    "-A OUTPUT -m owner --uid-owner \$uid -d 127.0.0.0/8 -j REJECT"; do
	iptables -C \${c#-A } 2>/dev/null || iptables \$c
done
netfilter-persistent save >/dev/null 2>&1 || true
systemctl daemon-reload
systemctl enable --now wg-quick@$ifn rsocks$n >/dev/null
wg pubkey < $ifn.key
EOF
)
cat <<EOF

edge side is up.  On the relay (console or ssh):
  relayctl init $EDGE_IP:$port $epub $net.2/30 $net.1
Then from the edge:  ping -I $net.1 $net.2   and
  curl -x socks5h://10.40.0.1:$socks https://ifconfig.me   (shows the relay's IP)
EOF
