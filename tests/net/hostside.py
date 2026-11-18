#!/usr/bin/env python3
"""Host half of the QEMU network test (tests/net/qemu-net-test.sh).

Talks to the guest through QEMU user networking: the guest reaches the
host's 127.0.0.1 as 10.0.2.2; the host reaches guest ports through
hostfwd (tcp 7101, udp 7102).  The guest announces "I am about to
listen" with a UDP datagram to port 7002, so the host never connects
before the guest's nc is ready.  Prints PASS/FAIL lines.
"""
import hashlib, os, socket, sys, threading, time

work = sys.argv[1]
MB = int(sys.argv[2]) if len(sys.argv) > 2 else 100
big = os.path.join(work, 'host-big')
with open(big, 'wb') as f:
    if os.environ.get('PATTERN'):
        # every 8-byte word is its own offset: shows what got lost where
        import struct
        f.write(b''.join(struct.pack('<Q', i * 8) for i in range((MB << 20) // 8)))
    else:
        f.write(os.urandom(MB << 20))
hbig = hashlib.sha256(open(big, 'rb').read()).hexdigest()
print(f'host: {MB} MiB file sha256 {hbig}', flush=True)

def tcp_sink():
    """guest -> host: receive one stream on 7001, report its hash."""
    s = socket.socket()
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind(('127.0.0.1', 7001)); s.listen(4)
    while True:
        c, _ = s.accept()
        h, n, t0 = hashlib.sha256(), 0, time.time()
        out = open(os.path.join(work, 'from-guest'), 'wb')
        while True:
            d = c.recv(1 << 16)
            if not d:
                break
            h.update(d); n += len(d); out.write(d)
        out.close()
        dt = time.time() - t0
        c.close()
        if n < 1000:
            print(f'host: tcp from guest: {n} bytes {h.hexdigest()[:16]}', flush=True)
        else:
            print(f'host: tcp from guest: {n} bytes sha256 {h.hexdigest()} '
                  f'in {dt:.2f}s = {n / dt / 1e6:.1f} MB/s', flush=True)

def send_big():
    time.sleep(1.0)
    for attempt in range(20):
        try:
            c = socket.create_connection(('127.0.0.1', 7101), timeout=30)
            t0 = time.time()
            with open(big, 'rb') as f:
                while True:
                    d = f.read(1 << 16)
                    if not d:
                        break
                    c.sendall(d)
            c.shutdown(socket.SHUT_WR)
            c.recv(1)       # wait for the guest to close
            dt = time.time() - t0
            c.close()
            print(f'host: tcp to guest: {MB} MiB in {dt:.2f}s = '
                  f'{(MB << 20) / dt / 1e6:.1f} MB/s', flush=True)
            return
        except OSError as e:
            print(f'host: connect to guest failed ({e}), retrying', flush=True)
            time.sleep(1)

def udp():
    u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    u.bind(('127.0.0.1', 7002))
    while True:
        d, a = u.recvfrom(2048)
        msg = d.decode(errors='replace').strip()
        print(f'host: udp from guest: {msg!r}', flush=True)
        if msg == 'ready-udp':
            time.sleep(0.5)
            o = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            o.sendto(b'udp-host-to-guest\n', ('127.0.0.1', 7102))
        elif msg == 'ready-tcp':
            threading.Thread(target=send_big, daemon=True).start()

threading.Thread(target=tcp_sink, daemon=True).start()
threading.Thread(target=udp, daemon=True).start()
time.sleep(float(sys.argv[3]) if len(sys.argv) > 3 else 600)
