# Relay: base minus the test programs and the desk tools, plus pf and
# sysctl, and relayctl to set up and inspect the tunnel.
. profiles/base/userland.sh
SBIN="$SBIN sysctl pfctl"
UBIN=$(drop "$UBIN" mg script ipcs ipcrm)
EXTRAS="$(drop "$EXTRAS" thrtest ipctests nettests) relayctl"
extra_relayctl() {
	install -m 755 profiles/relay/relayctl $R/usr/sbin/relayctl
	cp contrib/openbsd/etc/pf.os $R/etc/pf.os	# pfctl reads it even without os rules
}
