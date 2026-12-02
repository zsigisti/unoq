#!/usr/bin/env python3
"""rawlink.py — Python counterpart of tests/net/rawlink.c.

Same wire protocol (see the comment at the top of rawlink.c): unencrypted
UDP bulk transfer with sequence numbers, cumulative+bitmap ACKs,
selective retransmit and per-chunk hassh64 integrity.  Runs on the host
side of a board<->host benchmark; the board runs the C binary.

  rawlink.py send [-c CHUNK] [-w WIN] [-r MS] [-t SEC] [-n MIB] HOST PORT FILE
  rawlink.py recv [-c CHUNK] [-a N] [-t SEC] [-o OUT] PORT

hassh64 comes from a tiny shared library built from
userland/hassh64/hasshwrap.c (header-only hassh.h, ~60 ns/chunk in C):

  cc -O3 -march=native -shared -fPIC -I userland/hassh64 \
     -o obj/host/libhasshwrap.so userland/hassh64/hasshwrap.c

RAWLINK_HASSH overrides the library path; otherwise obj/host/ under the
repository root is tried, then libhasshwrap.so on the library path.

NOTE: -n MIB pattern mode is deterministic per chunk (random.Random
seeded by seq) but NOT bit-identical to the C xorshift pattern; the
stream hash is still self-consistent, so verification is unaffected.
"""
import ctypes, os, random, select, socket, struct, sys, time

TYPE_DATA, TYPE_ACK, TYPE_FIN, TYPE_DONE = 1, 2, 3, 4
HDATA, HFIN, HDONE, HACK = 16, 24, 12, 40
WINBITS = 256
DEFCHUNK, DEFWIN, DEFRTO, DEFIDLE, DEFACT = 8192, 128, 25, 15, 8
STATE_SIZE = 8192		# >= sizeof(hassh64_state)


def load_hassh():
    here = os.path.dirname(os.path.abspath(__file__))
    root = os.path.dirname(os.path.dirname(here))
    cands = [os.environ.get('RAWLINK_HASSH'),
             os.path.join(root, 'obj/host/libhasshwrap.so'),
             'libhasshwrap.so']
    lib = None
    for p in cands:
        if p and os.path.exists(p):
            lib = ctypes.CDLL(p)
            break
    if lib is None:
        sys.exit('rawlink: libhasshwrap.so not found (build '
                 'userland/hassh64/hasshwrap.c, see the header comment)')
    vp = ctypes.c_void_p
    lib.hw_init.argtypes = [vp, ctypes.c_uint64]
    lib.hw_init.restype = None
    lib.hw_update.argtypes = [vp, vp, ctypes.c_size_t]
    lib.hw_update.restype = None
    lib.hw_digest.argtypes = [vp]
    lib.hw_digest.restype = ctypes.c_uint64
    return lib


class Hassher:
    """Streaming hassh64 over the ctypes wrapper."""

    def __init__(self, lib, seed=0):
        self.lib = lib
        self.st = ctypes.create_string_buffer(STATE_SIZE)
        lib.hw_init(ctypes.addressof(self.st), seed)

    def update(self, data):
        if data:
            self.lib.hw_update(ctypes.addressof(self.st), data, len(data))

    def digest(self):
        return self.lib.hw_digest(ctypes.addressof(self.st))


# one reusable state buffer for chunk_hash (single-threaded use)
_CHUNK_ST = None
_CHUNK_LIB = None


def chunk_hash(lib, seq, payload):
    """hassh64(seed 0) over the 4-byte BE seq followed by payload."""
    global _CHUNK_ST, _CHUNK_LIB
    if _CHUNK_ST is None or _CHUNK_LIB is not lib:
        _CHUNK_ST = ctypes.create_string_buffer(STATE_SIZE)
        _CHUNK_LIB = lib
    st = _CHUNK_ST
    lib.hw_init(ctypes.addressof(st), 0)
    lib.hw_update(ctypes.addressof(st), struct.pack('>I', seq), 4)
    lib.hw_update(ctypes.addressof(st), payload, len(payload))
    return lib.hw_digest(ctypes.addressof(st))


def now():
    return time.monotonic()


def die(msg):
    sys.exit('rawlink: ' + msg)


def usage():
    sys.exit(__doc__)


def fill_pattern(seq, n):
    """Deterministic per-chunk pattern (seeded by seq); fast path."""
    return random.Random(0x9e3779b9 ^ seq).randbytes(n)


def udpsock(bufsize=4 * 1024 * 1024):
    fd = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    for sz in (bufsize, bufsize // 2, 65536):
        try:
            fd.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, sz)
            fd.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, sz)
            break
        except OSError:
            continue
    return fd


# ---- sender ----

def send_main(argv):
    lib = load_hassh()
    host = port = file = None
    mib = -1
    chunk, win, rto, idle = DEFCHUNK, DEFWIN, DEFRTO, DEFIDLE
    i = 0
    while i < len(argv):
        a = argv[i]
        if a == '-c':
            i += 1; chunk = int(argv[i])
        elif a == '-w':
            i += 1; win = int(argv[i])
        elif a == '-r':
            i += 1; rto = int(argv[i])
        elif a == '-t':
            i += 1; idle = int(argv[i])
        elif a == '-n':
            i += 1; mib = int(argv[i])
        elif a.startswith('-'):
            usage()
        elif host is None:
            host = a; i += 1; port = int(argv[i])
        else:
            file = a
        i += 1
    if not host or not port or (file is None) == (mib < 0):
        usage()
    if not (64 <= chunk <= 65000 and 1 <= win <= WINBITS):
        usage()

    if mib >= 0:
        total = mib << 20
    else:
        total = os.path.getsize(file)
    nchunks = (total + chunk - 1) // chunk

    fd = udpsock()
    fd.connect((host, port))

    # slot: [seq or -1, last_tx, packet bytes]
    slots = [[-1, 0.0, None] for _ in range(win)]
    fhs = Hassher(lib)

    nxt = 0
    inflight = 0
    have_ack = False
    last_base = 0
    fin_sent = False
    done_ok = None
    resends = 0
    last_prog = last_rep = t0 = now()
    finfo = None if mib >= 0 else os.open(file, os.O_RDONLY)

    def build_chunk(seq):
        off = seq * chunk
        length = min(chunk, total - off)
        if mib >= 0:
            pay = fill_pattern(seq, length)
        else:
            pay = os.pread(finfo, length, off)
            if len(pay) != length:
                die('short read')
        fhs.update(pay)
        hdr = struct.pack('>BBHIQ', TYPE_DATA, 0, length, seq,
                          chunk_hash(lib, seq, pay))
        return hdr + pay

    while done_ok is None:
        t = now()
        # fill the window and send
        while inflight < win and nxt < nchunks and \
                (not have_ack or nxt < last_base + WINBITS):
            for s in slots:
                if s[0] < 0:
                    break
            else:
                break      # no free slot (shouldn't happen)
            seq = nxt
            pkt = build_chunk(seq)
            s[0], s[1], s[2] = seq, t, pkt
            try:
                fd.send(pkt)
            except (ConnectionRefusedError, ConnectionResetError):
                sys.exit('rawlink: receiver gone')
            except OSError as e:
                die(f'send: {e}')
            inflight += 1
            nxt += 1

        # all chunks acked -> FIN, then wait for DONE
        if not fin_sent and nxt >= nchunks and inflight == 0:
            fin = bytearray(HFIN)
            struct.pack_into('>B', fin, 0, TYPE_FIN)
            struct.pack_into('>I', fin, 4, nchunks)
            struct.pack_into('>Q', fin, 8, total)
            struct.pack_into('>Q', fin, 16, fhs.digest())
            try:
                fd.send(bytes(fin))
            except OSError as e:
                die(f'send fin: {e}')
            fin_sent = True
            last_prog = now()

        # retransmit stale unacked chunks
        rto_s = rto / 1000.0
        for s in slots:
            if s[0] >= 0 and t - s[1] > rto_s:
                try:
                    fd.send(s[2])
                except (ConnectionRefusedError, ConnectionResetError):
                    sys.exit('rawlink: receiver gone')
                except OSError:
                    pass
                s[1] = t
                resends += 1

        r, _, _ = select.select([fd], [], [], 0.002)
        if r:
            try:
                rx = fd.recv(65536 + 64)
            except (ConnectionRefusedError, ConnectionResetError):
                sys.exit('rawlink: receiver gone')
            except BlockingIOError:
                rx = b''
            if len(rx) >= HACK and rx[0] == TYPE_ACK:
                base = struct.unpack('>I', rx[4:8])[0]
                last_base = base
                have_ack = True
                for s in slots:
                    if s[0] >= 0 and s[0] < base:
                        s[0] = -1
                        inflight -= 1
                bits = rx[8:8 + 32]
                for b in range(WINBITS):
                    if not (bits[b >> 3] >> (b & 7)) & 1:
                        continue
                    seq = base + b
                    for s in slots:
                        if s[0] == seq:
                            s[0] = -1
                            inflight -= 1
                            break
                last_prog = now()
            elif len(rx) >= HDONE and rx[0] == TYPE_DONE:
                done_ok = rx[1] == 0
                sys.stderr.write('rawlink: receiver %s, %d bytes\n' %
                                 ('verified ok' if done_ok else
                                  'REPORTED MISMATCH',
                                  struct.unpack('>Q', rx[4:12])[0]))

        t = now()
        if t - last_rep > 5:
            last_rep = t
            done = min(nxt * chunk, total)
            sys.stderr.write('rawlink: %d/%d bytes, %d in flight\n'
                             % (done, total, inflight))
        if idle and t - last_prog > idle:
            sys.stderr.write('rawlink: idle timeout, aborting\n')
            return 1

    if finfo is not None:
        os.close(finfo)
    fd.close()
    dt = now() - t0
    print('send: %d bytes in %.3fs = %.1f MB/s (%d chunks, %d resends)%s'
          % (total, dt, total / dt / 1e6, nchunks, resends,
             '' if done_ok else ' [receiver reported mismatch]'))
    return 0 if done_ok else 1


# ---- receiver ----

def recv_main(argv):
    lib = load_hassh()
    chunk, ackn, idle = DEFCHUNK, DEFACT, DEFIDLE
    out = 'rawlink.out'
    port = 0
    i = 0
    while i < len(argv):
        a = argv[i]
        if a == '-c':
            i += 1; chunk = int(argv[i])
        elif a == '-a':
            i += 1; ackn = int(argv[i])
        elif a == '-t':
            i += 1; idle = int(argv[i])
        elif a == '-o':
            i += 1; out = argv[i]
        elif a.startswith('-'):
            usage()
        else:
            port = int(a)
        i += 1
    if not port or not (64 <= chunk <= 65000) or ackn < 1:
        usage()
    ackn = min(ackn, 256)

    fd = udpsock()
    fd.bind(('0.0.0.0', port))
    f = open(out, 'wb')
    fhs = Hassher(lib)
    # slot index = seq % WINBITS: [valid, seq, len, buf]
    slots = [[False, 0, 0, None] for _ in range(WINBITS)]
    base = 0
    fin_chunks = fin_total = fin_hash = 0
    fin_seen = False
    have_peer = False
    peer = None
    ackcount = 0
    written = 0
    last_prog = last_ack = now()
    t0 = 0.0	# transfer clock starts at the first packet
    sys.stderr.write('rawlink: listening on udp/%d -> %s\n' % (port, out))

    def build_ack():
        pkt = bytearray(HACK)
        pkt[0] = TYPE_ACK
        struct.pack_into('>I', pkt, 4, base)
        for b in range(WINBITS):
            seq = base + b
            s = slots[seq % WINBITS]
            if s[0] and s[1] == seq:
                pkt[8 + (b >> 3)] |= 1 << (b & 7)
        fd.sendto(bytes(pkt), peer)

    while True:
        t = now()
        r, _, _ = select.select([fd], [], [], 0.1 if have_peer else 2.0)
        if not r:
            if have_peer and (fin_seen or ackcount) and t - last_ack > 0.1:
                build_ack()
                last_ack = t
            if idle and t - last_prog > idle:
                sys.stderr.write('rawlink: idle timeout\n')
                return 1
            continue
        try:
            rx, peer = fd.recvfrom(65536 + 64)
        except BlockingIOError:
            continue
        if len(rx) < HDATA:
            continue
        last_prog = now()
        if not t0:
            t0 = last_prog

        if rx[0] == TYPE_DATA:
            length = struct.unpack('>H', rx[2:4])[0]
            seq = struct.unpack('>I', rx[4:8])[0]
            if length == 0 or length > chunk or len(rx) < HDATA + length:
                continue
            if not have_peer:
                have_peer = True
                sys.stderr.write('rawlink: peer %s:%d\n' % (peer[0], peer[1]))
            # verify hash before anything else
            pay = rx[HDATA:HDATA + length]
            st = ctypes.create_string_buffer(STATE_SIZE)
            lib.hw_init(ctypes.addressof(st), 0)
            lib.hw_update(ctypes.addressof(st), struct.pack('>I', seq), 4)
            lib.hw_update(ctypes.addressof(st), pay, length)
            if lib.hw_digest(ctypes.addressof(st)) != \
                    struct.unpack('>Q', rx[8:16])[0]:
                sys.stderr.write('rawlink: bad chunk hash seq %u (drop)\n'
                                 % seq)
                continue
            if seq < base or seq >= base + WINBITS:
                continue    # dup or beyond window
            s = slots[seq % WINBITS]
            if not (s[0] and s[1] == seq):
                s[0], s[1], s[2] = True, seq, length
                s[3] = pay
            # write everything now contiguous
            while True:
                s = slots[base % WINBITS]
                if not (s[0] and s[1] == base):
                    break
                f.write(s[3])
                fhs.update(s[3])
                written += s[2]
                s[0] = False
                base += 1
            ackcount += 1
            if ackcount % ackn == 0:
                build_ack()
                last_ack = now()
        elif rx[0] == TYPE_FIN and len(rx) >= HFIN:
            fin_chunks = struct.unpack('>I', rx[4:8])[0]
            fin_total = struct.unpack('>Q', rx[8:16])[0]
            fin_hash = struct.unpack('>Q', rx[16:24])[0]
            fin_seen = True
            build_ack()
            last_ack = now()
        else:
            continue

        # complete? all nchunks written (base counts them)
        if fin_seen and base >= fin_chunks:
            status = 0
            if written != fin_total or fhs.digest() != fin_hash:
                status = 1
                sys.stderr.write('rawlink: MISMATCH wrote %d want %d\n'
                                 % (written, fin_total))
            done = bytearray(HDONE)
            done[0] = TYPE_DONE
            done[1] = status
            struct.pack_into('>Q', done, 4, written)
            fd.sendto(bytes(done), peer)
            f.flush()
            f.close()
            dt = now() - t0
            print('recv: %d bytes in %.3fs = %.1f MB/s (%d chunks)%s'
                  % (written, dt, written / dt / 1e6, base,
                     ' HASH/SIZE MISMATCH' if status else ''))
            return status


if __name__ == '__main__':
    if len(sys.argv) < 2:
        usage()
    if sys.argv[1] == 'send':
        sys.exit(send_main(sys.argv[2:]))
    if sys.argv[1] == 'recv':
        sys.exit(recv_main(sys.argv[2:]))
    usage()
