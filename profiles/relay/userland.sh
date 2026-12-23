# Relay: base minus the test programs and the desk tools, plus pf and
# relayctl to set up and inspect the tunnel.
. profiles/base/userland.sh
SBIN="$SBIN pfctl"
UBIN=$(drop "$UBIN" mg script ipcs ipcrm)
EXTRAS="$(drop "$EXTRAS" btd modemd ntpd ssh thrtest ipctests nettests polltest malloctest) relayctl"
extra_relayctl() {
	install -m 755 profiles/relay/relayctl $R/usr/sbin/relayctl
	cp contrib/openbsd/etc/pf.os $R/etc/pf.os	# pfctl reads it even without os rules
}
