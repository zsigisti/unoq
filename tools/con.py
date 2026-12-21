#!/usr/bin/env python3
"""Drive the unoq shell on the board's USB console (/dev/ttyACM*).

  con.py sh 'command' [timeout]   run a command, print its output, exit with its status
  con.py put <local> <remote>     copy a file (gzip + base64), verified by hassh64
  con.py get <remote> <local>     copy a file from the board, verified by hassh64
  con.py wait [timeout]           wait until the console answers
"""
import base64, fcntl, glob, gzip, os, re, select, subprocess, sys, termios, time, tty

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

def hassh64(path):
    """hassh64 of a host file, with a host build of the vendored source."""
    exe = os.path.join(ROOT, 'obj/host/hassh64')
    src = os.path.join(ROOT, 'userland/hassh64/hassh64.c')
    if not os.path.exists(exe) or os.path.getmtime(exe) < os.path.getmtime(src):
        os.makedirs(os.path.dirname(exe), exist_ok=True)
        subprocess.check_call(['cc', '-O2', '-march=native', '-o', exe, src])
    return subprocess.check_output([exe, '-f', path]).split()[0].decode()

# Shared with tools/webcon: whoever holds this lock owns the console.  webcon
# watches the file and lets go of the port as soon as anyone opens it.
LOCKFILE = os.environ.get('UNOQ_CONSOLE_LOCK',
                          '/tmp/unoq-console-%d.lock' % os.getuid())
_lockfd = None

def console_lock(timeout=15):
    global _lockfd
    if _lockfd is not None:
        return
    fd = os.open(LOCKFILE, os.O_RDWR | os.O_CREAT, 0o600)
    end = time.time() + timeout
    while True:
        try:
            fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
            _lockfd = fd    # held until this process exits
            return
        except BlockingIOError:
            if time.time() >= end:
                sys.exit('con: console lock %s still held after %d s' %
                         (LOCKFILE, timeout))
            time.sleep(0.1)

def opendev(timeout=0):
    console_lock()
    end = time.time() + timeout
    while True:
        # by USB id, never by ttyACM order: other ACM devices exist
        devs = sorted(glob.glob('/dev/serial/by-id/usb-unoq_*-if00'))
        if devs:
            try:
                fd = os.open(devs[0], os.O_RDWR | os.O_NOCTTY)
                tty.setraw(fd)
                # tools/webcon lets go of the port when it sees this open;
                # give it a moment, then drop anything read in between
                time.sleep(0.2)
                termios.tcflush(fd, termios.TCIFLUSH)
                return fd
            except OSError:
                pass
        if time.time() >= end:
            sys.exit('con: no UNO Q console (/dev/serial/by-id/usb-unoq_*)')
        time.sleep(1)

def writeall(fd, data):
    while data:
        n = os.write(fd, data)
        data = data[n:]

def rd(fd, sec, until=None):
    out = b''
    end = time.time() + sec
    while time.time() < end:
        r, _, _ = select.select([fd], [], [], 0.2)
        if r:
            try:
                d = os.read(fd, 65536)
            except OSError:
                break
            if not d:
                break
            out += d
            if until and until.search(out):
                break
    return out

_quiet = set()

def run(fd, cmd, timeout=60):
    if fd not in _quiet:
        # ksh's emacs mode redraws long lines; plain input echoes them once
        _quiet.add(fd)
        run(fd, 'set +o emacs', 5)
    rd(fd, 0.3)
    tag = 'Q%x' % (int(time.time() * 1000) & 0xffffff)
    # markers are split by quotes in the command, so its echo never matches
    # a subshell: "set -e", "exit" or cd in cmd never touch the login shell
    # "( " with a space: "((" would start a ksh arithmetic expression
    os.write(fd, ('\x15echo "%s"_S; ( %s\n); echo "%s"_$?_END\r' % (tag, cmd, tag)).encode())
    pat = re.compile(rb'\n' + tag.encode() + rb'_(\d+)_END')
    out = rd(fd, timeout, pat)
    m = pat.search(out)
    text = out.decode(errors='replace').replace('\r', '')
    i = text.find(tag + '_S\n')
    text = text[i + len(tag) + 3:] if i >= 0 else ''
    text = re.sub('\n?' + tag + r'_\d+_END.*', '\n', text, flags=re.S)
    if text == '\n':
        text = ''
    if not m:
        return text, None
    return text, int(m.group(1))

def put(fd, local, remote):
    raw = open(local, 'rb').read()
    want = hassh64(local)
    gz = gzip.compress(raw, 6)
    b64 = base64.encodebytes(gz).decode()
    lines = b64.splitlines()
    run(fd, 'stty -echo')
    tmp = remote + '.gz'
    rd(fd, 0.3)
    os.write(fd, ('b64decode -o %s\r' % tmp).encode())
    time.sleep(0.3)
    os.write(fd, b'begin-base64 644 x\r')
    t0 = time.time()
    chunk = []
    for i, l in enumerate(lines):
        chunk.append(l + '\r')
        if len(chunk) == 32 or i == len(lines) - 1:
            writeall(fd, ''.join(chunk).encode())
            chunk = []
            rd(fd, 0)	# the device NAKs while its tty queue is full
    os.write(fd, b'====\r')
    rd(fd, 1.0)
    dt = time.time() - t0
    hs = 'hassh64 -f' if not os.environ.get('CON_HASH') else os.environ['CON_HASH']
    out, st = run(fd, 'gunzip -f %s && %s %s; stty echo' % (tmp, hs, remote), 300)
    got = out.strip().splitlines()[-1].split()[0] if out.strip() else ''
    ok = got == want
    print('put %s -> %s: %d bytes (%d on the wire) in %.1fs, hassh64 %s'
          % (local, remote, len(raw), len(gz) * 4 // 3, dt, 'ok' if ok else 'MISMATCH ' + out))
    return 0 if ok else 1

def get(fd, remote, local):
    """Copy a file from the board (base64 over the console), hassh64-checked."""
    out, st = run(fd, 'hassh64 -f %s && b64encode %s x' % (remote, remote), 600)
    if st != 0:
        sys.stderr.write(out)
        return 1
    lines = out.replace('\r', '').split('\n')
    want = lines[0].split()[0]
    try:
        i = lines.index('begin-base64 644 x')
        j = lines.index('====', i)
    except ValueError:
        print('get: no base64 block in the output', file=sys.stderr)
        return 1
    open(local, 'wb').write(base64.b64decode(''.join(lines[i + 1:j])))
    ok = hassh64(local) == want
    print('get %s -> %s: %d bytes, hassh64 %s' % (remote, local,
          os.path.getsize(local), 'ok' if ok else 'MISMATCH'))
    return 0 if ok else 1

def main():
    a = sys.argv[1:]
    if not a:
        sys.exit(__doc__)
    if a[0] == 'wait':
        fd = opendev(int(a[1]) if len(a) > 1 else 120)
        out, st = run(fd, 'true', 10)
        sys.exit(0 if st == 0 else 1)
    fd = opendev(10)
    if a[0] == 'sh':
        out, st = run(fd, a[1], int(a[2]) if len(a) > 2 else 60)
        sys.stdout.write(out)
        if st is None:
            print('con: no exit status (timeout)', file=sys.stderr)
            sys.exit(124)
        sys.exit(st)
    if a[0] == 'put':
        sys.exit(put(fd, a[1], a[2]))
    if a[0] == 'get':
        sys.exit(get(fd, a[1], a[2]))
    sys.exit(__doc__)

if __name__ == '__main__':
    try:
        main()
    except OSError as e:
        # the ACM device vanishes whenever the board resets
        sys.exit('con: console lost (%s)' % e.strerror)
