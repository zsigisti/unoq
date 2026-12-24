#!/usr/bin/env python3
"""The PC's side of tests/soak/soak.sh: peer.py [port].  A connection sends
one word: "sha" gets the hash of 64 MiB of random data, "get" the data, "put"
and data get the hash of what arrived.  One line per connection."""
import hashlib, os, socketserver, sys, time

BLOB = os.urandom(64 << 20)
SHA = hashlib.sha256(BLOB).hexdigest()

class Peer(socketserver.StreamRequestHandler):
    timeout = 60
    def handle(self) -> None:
        word, t0, n = self.rfile.readline(16).strip().decode(errors='replace'), time.monotonic(), 0
        if word == 'sha':
            self.wfile.write(SHA.encode())
        elif word == 'get':
            self.wfile.write(BLOB); n = len(BLOB)
        elif word == 'put':
            h = hashlib.sha256()
            while d := self.rfile.read(1 << 16):
                h.update(d); n += len(d)
            self.wfile.write(h.hexdigest().encode())
            word += ' ok' if h.hexdigest() == SHA else ' WRONG'
        dt = time.monotonic() - t0
        print(time.strftime('%m-%d %H:%M:%S'), self.client_address[0], word,
              f'{n / 1048576 / dt:.1f} MiB/s' if n else '', flush=True)

class Server(socketserver.ThreadingTCPServer):
    allow_reuse_address, daemon_threads = True, True

Server(('', int(sys.argv[1]) if len(sys.argv) > 1 else 19300), Peer).serve_forever()
