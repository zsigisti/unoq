/*
 * Dump the kernel packet-path profiling counters (netprof).
 *
 * Reads net.inet.tcp.netprof (TCPCTL_NETPROF = 27) as a flat
 * uint64_t array and prints name = value per line.
 */
#include <sys/types.h>
#include <sys/sysctl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* keep in sync with enum netprof_counters in sys/net/netprof.h */
static const char *names[] = {
	"sosend_calls", "sosend_bytes", "sbwait",
	"tcp_send_calls", "tcp_send_bytes",
	"tcp_out_calls", "tcp_out_segs", "tcp_out_bytes",
	"tcp_out_copydata", "tcp_out_copydata_b",
	"tcp_out_copym", "tcp_out_copym_b",
	"tcp_out_tso", "tcp_out_winup",
	"tcp_in_pkts", "tcp_in_bytes", "tcp_in_data", "tcp_in_data_b",
	"tcp_in_mlist_runs", "tcp_in_mlist_pkts",
	"udp_out_calls", "udp_out_bytes",
	"udp_in_pkts", "udp_in_bytes",
	"ip_out_calls", "ip_out_bytes",
	"ip_in_calls", "ip_in_bytes",
	"ifout_local", "ifiq_enq", "ifiq_taskadd",
	"ifiq_runs", "ifiq_run_pkts",
	"ifin_runs", "ifin_pkts", "nsproto_enq",
	"m_get", "m_gethdr", "m_clget",
	"m_copym", "m_copym_b",
	"m_copydata", "m_copydata_b",
	"m_freem",
};

#define CTL_NET_ 4
#define PF_INET_ 2
#define IPPROTO_TCP_ 6
#define TCPCTL_NETPROF_ 27

int
main(int argc, char **argv)
{
	int mib[4] = { CTL_NET_, PF_INET_, IPPROTO_TCP_, TCPCTL_NETPROF_ };
	uint64_t buf[64];
	size_t len = sizeof(buf);
	int once = argc > 1 && !strcmp(argv[1], "-d");
	uint64_t prev[64];
	size_t i, n;

	memset(prev, 0, sizeof(prev));
	for (;;) {
		len = sizeof(buf);
		if (sysctl(mib, 4, buf, &len, NULL, 0) < 0) {
			perror("sysctl");
			return 1;
		}
		n = len / sizeof(uint64_t);
		if (n > sizeof(names) / sizeof(names[0]))
			n = sizeof(names) / sizeof(names[0]);
		if (!once)
			printf("--- netprof ---\n");
		for (i = 0; i < n; i++) {
			if (once) {
				printf("%-18s %12llu  (+%llu)\n", names[i],
				    (unsigned long long)buf[i],
				    (unsigned long long)(buf[i] - prev[i]));
			} else
				printf("%-18s %12llu\n", names[i],
				    (unsigned long long)buf[i]);
			prev[i] = buf[i];
		}
		fflush(stdout);
		if (once)
			break;
		sleep(2);
	}
	return 0;
}
