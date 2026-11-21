# relay: say whether the tunnel is set up (sourced by /etc/rc)
if [ -f /etc/hostname.wg0 ]; then
	echo "relay: wg0 $(ifconfig wg0 2>/dev/null | sed -n 's/.*wgpubkey //p')"
else
	echo "relay: no tunnel yet, run relayctl init"
fi
