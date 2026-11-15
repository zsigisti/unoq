#!/usr/bin/env python3
"""Read RAM from a Qualcomm SoC sitting in crash-dump mode (05c6:900e).

The firmware drops into Sahara "memory debug" mode after a fatal error.
We list the dump regions, read our kernel's message buffer (ramoops
layout at --addr) and optionally reset the board.  Run as root.

  sahara-dump.py [--addr 0xb8000000] [--len 0x100000] [--reset] [--table]
"""
import argparse, struct, sys
import usb.core, usb.util

HELLO, HELLO_RESP, RESET, RESET_RESP = 0x01, 0x02, 0x07, 0x08
MEMORY_DEBUG, MEMORY_READ = 0x09, 0x0A
MEMORY_DEBUG_64, MEMORY_READ_64 = 0x10, 0x11
MODE_MEMORY_DEBUG = 2


class Sahara:
    def __init__(self):
        self.dev = usb.core.find(idVendor=0x05c6, idProduct=0x900e)
        if self.dev is None:
            sys.exit('no Qualcomm dump-mode device (05c6:900e) found')
        try:
            if self.dev.is_kernel_driver_active(0):
                self.dev.detach_kernel_driver(0)
        except Exception:
            pass
        self.dev.set_configuration()
        intf = self.dev.get_active_configuration()[(0, 0)]
        self.ep_out = usb.util.find_descriptor(
            intf, custom_match=lambda e: usb.util.endpoint_direction(
                e.bEndpointAddress) == usb.util.ENDPOINT_OUT)
        self.ep_in = usb.util.find_descriptor(
            intf, custom_match=lambda e: usb.util.endpoint_direction(
                e.bEndpointAddress) == usb.util.ENDPOINT_IN)

    def read(self, n=0x1000, timeout=3000):
        return bytes(self.ep_in.read(n, timeout))

    def write(self, b):
        self.ep_out.write(b, 3000)

    def handshake(self):
        pkt = self.read()
        cmd, ln = struct.unpack_from('<II', pkt)
        if cmd != HELLO:
            sys.exit(f'expected HELLO, got cmd {cmd:#x}')
        ver, vmin, maxlen, mode = struct.unpack_from('<IIII', pkt, 8)
        print(f'sahara: hello v{ver} (min {vmin}), mode {mode}')
        resp = struct.pack('<IIIIII', HELLO_RESP, 0x30, 2, 1, 0,
                           MODE_MEMORY_DEBUG) + b'\0' * 24
        self.write(resp)
        pkt = self.read()
        cmd, ln = struct.unpack_from('<II', pkt)
        if cmd == MEMORY_DEBUG_64:
            self.wide = True
            self.table_addr, self.table_len = struct.unpack_from('<QQ',
                                                                 pkt, 8)
        elif cmd == MEMORY_DEBUG:
            self.wide = False
            self.table_addr, self.table_len = struct.unpack_from('<II',
                                                                 pkt, 8)
        else:
            sys.exit(f'expected MEMORY_DEBUG, got cmd {cmd:#x}')
        print(f'sahara: memory table at {self.table_addr:#x}, '
              f'{self.table_len} bytes ({"64" if self.wide else "32"}-bit)')

    chunk = 0x1000

    def mem(self, addr, length):
        out = bytearray()
        while length > 0:
            n = min(length, self.chunk)
            if self.wide:
                self.write(struct.pack('<IIQQ', MEMORY_READ_64, 24, addr, n))
            else:
                self.write(struct.pack('<IIII', MEMORY_READ, 16, addr, n))
            got = b''
            while len(got) < n:
                got += self.read(n - len(got), 5000)
            if n % 512 == 0:
                # a reply that ends on a packet boundary is followed by
                # a zero-length packet; it must be consumed or the next
                # request stalls
                try:
                    self.read(512, 200)
                except Exception:
                    pass
            out += got
            addr += n
            length -= n
        return bytes(out)

    def regions(self):
        raw = self.mem(self.table_addr, self.table_len)
        size = 64 if self.wide else 52
        fmt = '<QQQ20s20s' if self.wide else '<III20s20s'
        regs = []
        for off in range(0, len(raw) - size + 1, size):
            pref, base, ln, desc, name = struct.unpack_from(fmt, raw, off)
            regs.append((base, ln, desc.split(b'\0')[0].decode(errors='replace'),
                         name.split(b'\0')[0].decode(errors='replace')))
        return regs

    def reset(self):
        self.write(struct.pack('<II', RESET, 8))
        try:
            self.read(timeout=2000)
        except Exception:
            pass


def ramoops_text(buf):
    sig, start, size = struct.unpack_from('<III', buf)
    if sig != 0x43474244:
        return None, f'no DBGC signature (got {sig:#x})'
    data = buf[12:]
    cap = len(data)
    if size > cap or start > cap:
        return None, f'bad header start={start} size={size}'
    if size < cap:
        text = data[:size]
    else:
        text = data[start:] + data[:start]
    return text.decode(errors='replace'), None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--addr', type=lambda x: int(x, 0), default=0xb8000000)
    ap.add_argument('--len', type=lambda x: int(x, 0), default=0x100000)
    ap.add_argument('--table', action='store_true')
    ap.add_argument('--reset', action='store_true')
    ap.add_argument('--usbreset', action='store_true',
                    help='USB-reset the device first to restart the protocol')
    ap.add_argument('--resume', action='store_true',
                    help='device already past HELLO (64-bit memory debug)')
    ap.add_argument('--raw', help='also save the raw region to this file')
    a = ap.parse_args()

    s = Sahara()
    if a.usbreset:
        import time
        s.dev.reset()
        time.sleep(2)
        s = Sahara()
    if a.resume:
        s.wide = True
        try:
            junk = s.read(0x10000, 500)
            print(f'sahara: drained {len(junk)} stale bytes')
        except Exception:
            pass
        regs = []
    else:
        s.handshake()
        regs = s.regions()	# the firmware wants the table read first
    if a.table:
        for base, ln, desc, name in regs:
            print(f'  {base:#014x} {ln:#012x} {desc:20} {name}')
    covered = any(b <= a.addr and a.addr + a.len <= b + l for b, l, _, _ in
                  regs)
    if regs and not covered:
        print(f'warning: {a.addr:#x} is not inside a listed dump region; '
              'trying anyway')
    buf = s.mem(a.addr, a.len)
    if a.raw:
        open(a.raw, 'wb').write(buf)
    text, err = ramoops_text(buf)
    if err:
        print('msgbuf:', err)
    else:
        print('----- kernel log -----')
        print(text)
        print('----- end -----')
    if a.reset:
        print('sahara: resetting the board')
        s.reset()


if __name__ == '__main__':
    main()
