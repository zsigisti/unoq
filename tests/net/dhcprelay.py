#!/usr/bin/env python3
"""
Host side of tests/net/qemu-dhcp-test.sh, relay case: the far end of a
QEMU '-netdev dgram' NIC (one Ethernet frame per UDP datagram) playing
the board's PC: 10.0.0.1 answers ARP and ping, and a DHCP server behind a
relay on 10.0.0.1 answers the way a relayed home router does:

  - offers/acks come from the relay (IP 10.0.0.1, port 67) to the
    client's MAC and the offered address (unicast, broadcast flag unset),
    with giaddr 10.0.0.1 and server identifier 192.168.0.1 (off-link);
  - renewals are unicast by the client to 192.168.0.1 through the
    default gateway 10.0.0.1 and acked from there.

The server stays silent for --delay seconds after the first DISCOVER, so
the guest's rc fallback runs first and the lease arrives later.

usage: dhcprelay.py <listen-port> <qemu-port> [--delay S] [--lease S]
"""
import argparse, socket, struct, sys, time

RELAY_MAC = bytes.fromhex('02aabbccdd01')
RELAY_IP = socket.inet_aton('10.0.0.1')
SERVER_ID = socket.inet_aton('192.168.0.1')
OFFER_IP = socket.inet_aton('10.0.0.50')
MASK = socket.inet_aton('255.255.255.0')


def log(*a):
    print(f'{time.monotonic() - T0:7.2f}', *a, flush=True)


def csum(b):
    if len(b) % 2:
        b += b'\0'
    s = sum(struct.unpack(f'!{len(b) // 2}H', b))
    while s >> 16:
        s = (s & 0xffff) + (s >> 16)
    return ~s & 0xffff


def ip_pkt(src, dst, proto, payload):
    h = struct.pack('!BBHHHBBH4s4s', 0x45, 0, 20 + len(payload), 0, 0, 64,
                    proto, 0, src, dst)
    h = h[:10] + struct.pack('!H', csum(h)) + h[12:]
    return h + payload


def udp_pkt(src, dst, sport, dport, data):
    u = struct.pack('!HHHH', sport, dport, 8 + len(data), 0) + data
    ph = src + dst + struct.pack('!BBH', 0, 17, len(u))
    c = csum(ph + u) or 0xffff
    return ip_pkt(src, dst, 17, u[:6] + struct.pack('!H', c) + u[8:])


def eth(dst, payload, etype=0x0800):
    return dst + RELAY_MAC + struct.pack('!H', etype) + payload


def dhcp_reply(req, mtype, lease):
    op, htype, hlen, hops, xid, secs, flags = struct.unpack('!BBBBIHH',
                                                            req[:12])
    chaddr = req[28:44]
    opts = bytes([53, 1, mtype, 54, 4]) + SERVER_ID + \
        bytes([51, 4]) + struct.pack('!I', lease) + \
        bytes([1, 4]) + MASK + bytes([3, 4]) + RELAY_IP + \
        bytes([6, 4]) + RELAY_IP + bytes([255])
    hdr = struct.pack('!BBBBIHH4s4s4s4s16s', 2, htype, hlen, 1, xid, 0,
                      flags, b'\0' * 4, OFFER_IP, b'\0' * 4, RELAY_IP,
                      chaddr)
    return hdr + b'\0' * 192 + bytes.fromhex('63825363') + opts


def dhcp_opts(b):
    o, i = {}, 240
    while i < len(b) and b[i] != 255:
        if b[i] == 0:
            i += 1
            continue
        o[b[i]] = b[i + 2:i + 2 + b[i + 1]]
        i += 2 + b[i + 1]
    return o


def main():
    global T0
    ap = argparse.ArgumentParser()
    ap.add_argument('port', type=int)
    ap.add_argument('qport', type=int)
    ap.add_argument('--delay', type=float, default=0)
    ap.add_argument('--lease', type=int, default=3600)
    ap.add_argument('--run', type=float, default=180)
    a = ap.parse_args()
    T0 = time.monotonic()
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.bind(('127.0.0.1', a.port))
    s.settimeout(1)
    peer = ('127.0.0.1', a.qport)
    first = None
    while time.monotonic() - T0 < a.run:
        try:
            f, _ = s.recvfrom(65536)
        except socket.timeout:
            continue
        dmac, smac, et = f[:6], f[6:12], struct.unpack('!H', f[12:14])[0]
        p = f[14:]
        if et == 0x0806 and p[6:8] == b'\0\1' and p[24:28] == RELAY_IP:
            rep = struct.pack('!HHBBH', 1, 0x0800, 6, 4, 2) + RELAY_MAC + \
                RELAY_IP + p[8:14] + p[14:18]
            s.sendto(eth(smac, rep, 0x0806), peer)
            continue
        if et != 0x0800:
            continue
        hl = (p[0] & 15) * 4
        proto, src, dst = p[9], p[12:16], p[16:20]
        if proto == 1 and dst == RELAY_IP and p[hl] == 8:	# echo request
            icmp = b'\0\0\0\0' + p[hl + 4:]
            icmp = icmp[:2] + struct.pack('!H', csum(icmp)) + icmp[4:]
            s.sendto(eth(smac, ip_pkt(RELAY_IP, src, 1, icmp)), peer)
            continue
        if proto != 17 or struct.unpack('!H', p[hl + 2:hl + 4])[0] != 67:
            continue
        d = p[hl + 8:]
        o = dhcp_opts(d)
        mt = o.get(53, b'\0')[0]
        flags = struct.unpack('!H', d[10:12])[0]
        how = 'broadcast' if dst == b'\xff' * 4 else \
            f'unicast to {socket.inet_ntoa(dst)}'
        name = {1: 'DISCOVER', 3: 'REQUEST', 7: 'RELEASE'}.get(mt, mt)
        log(f'client {name} {how}, ciaddr {socket.inet_ntoa(d[12:16])},'
            f' broadcast flag {"set" if flags & 0x8000 else "unset"}')
        if first is None:
            first = time.monotonic()
        if time.monotonic() - first < a.delay:
            log('  (silent: delay)')
            continue
        if mt == 1:
            rep, what = dhcp_reply(d, 2, a.lease), 'OFFER'
        elif mt == 3:
            rep, what = dhcp_reply(d, 5, a.lease), 'ACK'
        else:
            continue
        if dst == SERVER_ID:	# renewal: the server answers directly
            frm, kind = SERVER_ID, 'from server 192.168.0.1'
        else:
            frm, kind = RELAY_IP, 'via relay 10.0.0.1, giaddr 10.0.0.1'
        s.sendto(eth(smac, udp_pkt(frm, OFFER_IP, 67, 68, rep)), peer)
        log(f'  sent {what} unicast to 10.0.0.50 {kind}')


if __name__ == '__main__':
    main()
