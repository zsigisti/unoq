#!/usr/bin/env python3
"""rawlinkbench.py — board<->host bulk-transfer benchmark: rawlink vs nc.

Runs the same payload both ways over the board's USB-ethernet link and
compares unencrypted rawlink (tests/net/rawlink.c on the board,
tests/net/rawlink.c native or tests/net/rawlink.py on the host) against
the nc(1) TCP baseline.  Reports MB/s and, where easy, CPU time.

  rawlinkbench.py [--mb N] [--board IP] [--host IP] [--dir DIR]
                  [--skip-nc] [--skip-rawlink]

Needs: tools/con.py console access (BOARD-LOCK discipline is the
caller's job), tools/xcc for the board binary, cc for the host one.
"""
import argparse, os, re, subprocess, sys, threading, time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
CON = os.path.join(ROOT, 'tools/con.py')
XCC = os.path.join(ROOT, 'tools/xcc')
RAWLINK_C = os.path.join(HERE, 'rawlink.c')


def sh(board_cmd, timeout=120):
    """Run a command on the board, return (output, status)."""
    p = subprocess.run(['python3', CON, 'sh', board_cmd, str(timeout)],
                       capture_output=True, text=True, timeout=timeout + 30)
    return p.stdout + p.stderr, p.returncode


def board_ip():
    out, _ = sh('ifconfig')
    # first non-loopback IPv4 on an interface
    cur = None
    for line in out.splitlines():
        m = re.match(r'^(\S+):', line)
        if m:
            cur = m.group(1)
        m = re.search(r'inet (\d+\.\d+\.\d+\.\d+)', line)
        if m and cur and not cur.startswith('lo'):
            return m.group(1)
    sys.exit('rawlinkbench: no board IPv4 found in ifconfig output')


def host_ip():
    s = __import__('socket').socket(__import__('socket').AF_INET,
                                    __import__('socket').SOCK_DGRAM)
    s.connect(('192.168.0.1', 80))
    return s.getsockname()[0]


def hassh64_host(path):
    exe = '/tmp/rawlinkbench-hassh64'
    src = os.path.join(ROOT, 'userland/hassh64/hassh64.c')
    if not os.path.exists(exe):
        subprocess.check_call(['cc', '-O2', '-o', exe, src])
    return subprocess.check_output([exe, '-f', path]).split()[0].decode()


def mbps(n, dt):
    return n / dt / 1e6 if dt > 0 else 0.0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--mb', type=int, default=64)
    ap.add_argument('--board', default=None)
    ap.add_argument('--host', default=None)
    ap.add_argument('--dir', default='/tmp/rawlinkbench')
    ap.add_argument('--host-peer', default='c',
                    choices=['c', 'py'],
                    help='host-side rawlink implementation')
    ap.add_argument('--chunk', type=int, default=1400,
                    help='rawlink payload bytes per datagram (<=1472 '
                         'avoids IP fragmentation on the NCM link)')
    ap.add_argument('--skip-nc', action='store_true')
    ap.add_argument('--skip-rawlink', action='store_true')
    a = ap.parse_args()

    os.makedirs(a.dir, exist_ok=True)
    nbytes = a.mb << 20
    bip = a.board or board_ip()
    hip = a.host or host_ip()
    print(f'board {bip}  host {hip}  payload {a.mb} MiB', flush=True)

    # binaries
    hraw = os.path.join(a.dir, 'rawlink-host')
    subprocess.check_call(['cc', '-O2', '-Wall', '-o', hraw, RAWLINK_C])
    traw = os.path.join(a.dir, 'rawlink-target')
    subprocess.check_call([XCC, '-O2', '-Wall', '-o', traw, RAWLINK_C])
    subprocess.check_call(['python3', CON, 'put', traw, '/tmp/rawlink'],
                          stdout=subprocess.DEVNULL)
    sh('chmod +x /tmp/rawlink')

    # test payload on both ends
    local = os.path.join(a.dir, 'bench.bin')
    if not os.path.exists(local) or os.path.getsize(local) != nbytes:
        # deterministic pattern, same generator as rawlink -n would give
        # is unnecessary: any bytes work, hassh64 verifies integrity
        with open(local, 'wb') as f:
            left = nbytes
            blk = os.urandom(1 << 20)
            while left > 0:
                f.write(blk[:min(left, len(blk))])
                left -= min(left, len(blk))
    # same content on the board (dd from urandom is fine: we compare
    # per-direction, not cross-direction)
    sh('dd if=/dev/urandom of=/tmp/bb bs=1m count=%d 2>/dev/null' % a.mb,
       timeout=120)
    bout0, _ = sh('hassh64 -f /tmp/bb', timeout=120)
    bb_hash = bout0.split()[0] if bout0.split() else None

    results = []

    def note(name, direction, mbs, cpu=''):
        results.append((name, direction, mbs, cpu))
        print(f'{name:8s} {direction:9s} {mbs:7.1f} MB/s  {cpu}', flush=True)

    # ---------- nc, host -> board ----------
    if not a.skip_nc:
        lp = 17500
        sh('nc -d -l %d > /tmp/nc-rx' % lp)
        time.sleep(0.5)
        t0 = time.time()
        p = subprocess.run(['nc', '-N', bip, str(lp)],
                           stdin=open(local, 'rb'),
                           stdout=subprocess.DEVNULL, timeout=600)
        dt = time.time() - t0
        out, _ = sh('hassh64 -f /tmp/nc-rx', timeout=120)
        ok = out.split() and out.split()[0] == hassh64_host(local)
        note('nc', 'h->b', mbps(nbytes, dt), 'ok' if ok else 'HASH-MISMATCH')
        sh('rm -f /tmp/nc-rx')

    # ---------- nc, board -> host ----------
    if not a.skip_nc:
        lp = 17501
        outp = os.path.join(a.dir, 'nc-from-board')
        hp = subprocess.Popen(['nc', '-l', '-p', str(lp)],
                              stdout=open(outp, 'wb'))
        time.sleep(0.5)
        out, _ = sh('time nc -N %s %d < /tmp/bb' % (hip, lp), timeout=600)
        hp.wait(timeout=60)
        m = re.search(r'(\d+)m([\d.]+)s real\s+(\d+)m([\d.]+)s user\s+(\d+)m([\d.]+)s sys', out)
        if m:
            dt = int(m.group(1)) * 60 + float(m.group(2))
            cpu = 'cpu %.1fs' % (int(m.group(3)) * 60 + float(m.group(4)) +
                                 int(m.group(5)) * 60 + float(m.group(6)))
        else:
            dt, cpu = None, ''
        ok = os.path.exists(outp) and bb_hash and \
            hassh64_host(outp) == bb_hash
        note('nc', 'b->h', mbps(nbytes, dt or 0), cpu + (' ok' if ok else ' MISMATCH'))

    # ---------- rawlink, host -> board ----------
    if not a.skip_rawlink:
        lp = 17502
        res = {}
        def board_recv():
            res['out'], res['st'] = sh(
                'time /tmp/rawlink recv -c %d -o /tmp/rl-rx %d' % (a.chunk, lp), timeout=600)
        th = threading.Thread(target=board_recv)
        th.start()
        time.sleep(1.0)
        t0 = time.time()
        p = subprocess.run([hraw, 'send', '-c', str(a.chunk), bip, str(lp), local],
                           capture_output=True, text=True, timeout=600)
        dt = time.time() - t0
        th.join(timeout=120)
        bout = res.get('out', '')
        m = re.search(r'(\d+\.\d+)\s+real\s+(\d+\.\d+)\s+user\s+(\d+\.\d+)\s+sys',
                      bout)
        cpu = f'cpu {float(m.group(2)) + float(m.group(3)):.1f}s' if m else ''
        ok = 'verified ok' in p.stdout + p.stderr and \
            'recv:' in bout and 'MISMATCH' not in bout
        note('rawlink', 'h->b', mbps(nbytes, dt),
             cpu + (' ok' if ok else ' FAIL ' + (p.stdout + bout)[-200:]))
        sh('rm -f /tmp/rl-rx')

    # ---------- rawlink, board -> host ----------
    if not a.skip_rawlink:
        lp = 17503
        outp = os.path.join(a.dir, 'rl-from-board')
        hp = subprocess.Popen([hraw, 'recv', '-c', str(a.chunk),
                               '-o', outp, str(lp)],
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                              text=True)
        time.sleep(1.0)
        out, _ = sh('time /tmp/rawlink send -c %d %s %d /tmp/bb' % (a.chunk, hip, lp),
                    timeout=600)
        so, se = hp.communicate(timeout=120)
        m = re.search(r'(\d+)m([\d.]+)s real\s+(\d+)m([\d.]+)s user\s+(\d+)m([\d.]+)s sys', out)
        if m:
            dt = int(m.group(1)) * 60 + float(m.group(2))
            cpu = 'cpu %.1fs' % (int(m.group(3)) * 60 + float(m.group(4)) +
                                 int(m.group(5)) * 60 + float(m.group(6)))
        else:
            dt, cpu = None, ''
        ok = 'recv:' in so + se and 'MISMATCH' not in so + se and \
            os.path.exists(outp)
        note('rawlink', 'b->h', mbps(nbytes, dt or 0),
             cpu + (' ok' if ok else ' FAIL'))

    print('\nsummary:')
    for name, d, mbs, cpu in results:
        print(f'  {name:8s} {d:9s} {mbs:7.1f} MB/s  {cpu}')


if __name__ == '__main__':
    main()
