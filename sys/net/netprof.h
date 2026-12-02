/*
 * netprof: lightweight packet-path counters for throughput profiling.
 *
 * One cpumem counter array, bumped on per-packet (not per-byte) events
 * in the TCP/UDP send and receive paths, the mbuf allocator and the
 * interface queues.  Read back through net.inet.tcp.netprof
 * (TCPCTL_NETPROF) as a flat array of uint64_t; tests/net/netprof.c
 * prints it with names.
 */
#ifndef _NET_NETPROF_H_
#define _NET_NETPROF_H_

#ifdef _KERNEL

#include <sys/percpu.h>

enum netprof_counters {
	/* socket send path */
	np_sosend_calls,	/* sosend() entries */
	np_sosend_bytes,	/* bytes requested via uio */
	np_sbwait,		/* times a sender/receiver slept in sbwait */
	np_tcp_send_calls,	/* tcp_send() (PRU_SEND) entries */
	np_tcp_send_bytes,	/* bytes appended to snd sb */

	/* tcp_output */
	np_tcp_out_calls,	/* tcp_output() entries */
	np_tcp_out_segs,	/* segments handed to ip_output */
	np_tcp_out_bytes,	/* payload bytes in those segments */
	np_tcp_out_copydata,	/* segments via m_copydata (fits hdr mbuf) */
	np_tcp_out_copydata_b,
	np_tcp_out_copym,	/* segments via m_copym chain */
	np_tcp_out_copym_b,
	np_tcp_out_tso,		/* TSO superpackets built */
	np_tcp_out_winup,	/* ACK/window-update-only outputs */

	/* tcp_input */
	np_tcp_in_pkts,		/* tcp_input_solocked() calls */
	np_tcp_in_bytes,	/* IP payload bytes seen */
	np_tcp_in_data,		/* packets carrying data (th_off < tlen) */
	np_tcp_in_data_b,	/* data bytes */
	np_tcp_in_mlist_runs,	/* tcp_input_mlist() runs */
	np_tcp_in_mlist_pkts,	/* packets in those runs */

	/* UDP */
	np_udp_out_calls,
	np_udp_out_bytes,
	np_udp_in_pkts,
	np_udp_in_bytes,

	/* IP layer */
	np_ip_out_calls,
	np_ip_out_bytes,
	np_ip_in_calls,
	np_ip_in_bytes,

	/* loopback / local delivery queues */
	np_ifout_local,		/* if_output_local() calls */
	np_ifiq_enq,		/* ifiq_enqueue_qlim() calls */
	np_ifiq_taskadd,	/* task_add() kicks from ifiq paths */
	np_ifiq_runs,		/* ifiq_process() runs */
	np_ifiq_run_pkts,	/* mbufs dequeued per run (total) */
	np_ifin_runs,		/* if_input_process() runs */
	np_ifin_pkts,		/* mbufs processed per run (total) */
	np_nsproto_enq,		/* mbufs enqueued to ns->ns_proto */

	/* mbuf allocator */
	np_m_get,
	np_m_gethdr,
	np_m_clget,
	np_m_copym,
	np_m_copym_b,
	np_m_copydata,
	np_m_copydata_b,
	np_m_freem,

	np_nctrs
};

extern struct cpumem *netprofcounters;

static inline void
netprof_inc(enum netprof_counters c)
{
	counters_inc(netprofcounters, c);
}

static inline void
netprof_add(enum netprof_counters c, uint64_t v)
{
	counters_add(netprofcounters, c, v);
}

#endif /* _KERNEL */
#endif /* _NET_NETPROF_H_ */
