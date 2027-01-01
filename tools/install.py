#!/usr/bin/env python3
"""Install unoq on an Arduino UNO Q plugged into this PC, or update it.

usage: install.sh [options]

  --check        look at the board and the latest release, change nothing
  -y, --yes      don't ask before an update; wait for a release that is building
  --wipe         don't ask before Arduino's Linux is replaced
  --backup DIR   where backups go (default ~/unoq-backup)
  --no-wait      don't ask to wait for a newer commit, take the latest release
  --force        install even if the board has this release already
  --keep N       after an update, delete all but the N newest update backups
  --restore DIR  put an update backup back onto a board that still starts
  --arduq        install the arduq command without asking
  --no-arduq     don't offer it

A board that runs unoq: its files are backed up, the new system is unpacked
over the old one and the new kernel started once.  Only if it comes up does it
become the default; otherwise the old programs are put back.

A board with Arduino's Linux: unoq is started once from memory, the whole eMMC
is copied to this PC, and only then is the disk written.  Until that point a
reset brings Arduino's Linux back.
"""
import argparse, binascii, getpass, glob, hashlib, json, os, re, shlex, shutil
import signal, socket, struct, subprocess, sys, tarfile, tempfile, threading, time, uuid, zipfile
import urllib.error, urllib.request

import con

REPO = os.environ.get('UNOQ_REPO', 'zsigisti/unoq')
WEB = 'https://github.com/' + REPO
API = 'https://api.github.com/repos/' + REPO

# The cable's Ethernet has fixed addresses (sys/dev/usb)
PC_MAC, PC_LL, BOARD_LL = '02:00:00:55:4e:01', 'fe80::ff:fe55:4e01', 'fe80::ff:fe55:4e02'
PORT = 5599

# tests/install only: a QEMU machine in place of the board
TEST = json.loads(os.environ.get('UNOQ_INSTALL_TEST', '{}'))
DISK = TEST.get('disk', 'sd0')

BOOTOPTS = 'msgbuf=0xb8000000,0x100000 panic=reboot emmc=rw qcuart qcrpm'
OPENBSD_GUID = uuid.UUID('824cc7a0-36a8-11e3-890a-952519ad3f61').bytes_le
LINUX_GUIDS = [uuid.UUID(u).bytes_le for u in (
    '0fc63daf-8483-4772-8e79-3d69d8477de4',     # Linux
    'b921b045-1df0-41c3-af44-4c6f280d3fae')]    # Linux root, arm64


# ---------- what the user sees ----------

TTY = sys.stdout.isatty()
COLOR = TTY and 'NO_COLOR' not in os.environ and os.environ.get('TERM') != 'dumb'
UTF = 'utf' in (sys.stdout.encoding or '').lower()
OK, BAD, WARN, DOT = ('✓', '✗', '!', '·') if UTF else ('ok', 'x', '!', '-')
FULL, EMPTY = ('━', '─') if UTF else ('#', '.')
SPIN = '⠋⠙⠹⠸⠼⠴⠦⠧⠇⠏' if UTF else '|/-\\'


class Stop(Exception):
    """Ends the installer with a message for the user."""


UNTOUCHED = 'Nothing on the board was changed.'
state = UNTOUCHED       # what somebody who stops the installer now should know
logfile = None


def set_state(s):
    global state
    state = s
    log('state: ' + s)


def log(s):
    if logfile:
        logfile.write('%s %s\n' % (time.strftime('%H:%M:%S'), s.rstrip()))
        logfile.flush()


def open_log():
    """A log of this run for bug reports; the last 10 are kept."""
    global logfile
    d = os.path.expanduser('~/.local/state/unoq')
    try:
        os.makedirs(d, mode=0o700, exist_ok=True)
        for old in sorted(glob.glob(d + '/install-*.log'))[:-9]:
            os.unlink(old)
        path = '%s/install-%s-%d.log' % (d, time.strftime('%Y%m%d-%H%M%S'), os.getpid())
        fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
        logfile = os.fdopen(fd, 'w', encoding='utf-8', errors='replace')
    except OSError:
        pass        # an install doesn't fail for that


class Critical:
    """Ctrl-C waits until this is through."""
    SIGS = (signal.SIGINT, signal.SIGTERM, signal.SIGHUP)

    def hold(self, *a):
        if not self.hit:
            self.hit = True
            warn('Stopping as soon as it is safe; please leave the board plugged in')

    def __enter__(self):
        self.hit = False
        self.old = [(s, signal.signal(s, self.hold)) for s in self.SIGS]

    def __exit__(self, kind, *a):
        for s, h in self.old:
            signal.signal(s, h)
        if self.hit and kind is None:
            raise KeyboardInterrupt


def step(name):
    """tests/install only: keep the disk as it is now, or die here, as if the
    cable had been pulled"""
    if name in TEST.get('snap', []):
        subprocess.check_call(['cp', '--sparse=always', TEST['image'],
                               '%s.%s' % (TEST['image'], name)])
    if TEST.get('die') == name:
        os._exit(9)


def paint(code, s):
    return '\033[%sm%s\033[0m' % (code, s) if COLOR else s


def bold(s): return paint('1', s)
def dim(s): return paint('2', s)


def clear():
    if TTY:
        sys.stdout.write('\r\033[K')


def line(mark, code, s):
    log('%s %s' % (mark, re.sub('\033\\[[0-9]*m', '', s)))
    clear()
    print('  %s %s' % (paint(code, mark), s), flush=True)


def ok(s): line(OK, '32', s)
def warn(s): line(WARN, '33', s)
def note(s): line(DOT, '2', dim(s))
def head(s): print('\n%s' % bold(s), flush=True)


def size(n):
    for u in ('B', 'kB', 'MB'):
        if n < 1000:
            return '%.0f %s' % (n, u)
        n /= 1000
    return '%.1f GB' % n


class Spinner:
    """with Spinner('text'): ... ; .text may change meanwhile"""
    paused = False      # while sudo asks for a password

    def __init__(self, text):
        self.text = text
        self.end = threading.Event()

    def run(self):
        t0, i = time.time(), 0
        while not self.end.wait(0.1):
            if Spinner.paused:
                continue
            s = int(time.time() - t0)
            clear()
            sys.stdout.write('  %s %s%s' % (paint('36', SPIN[i % len(SPIN)]),
                             self.text, dim('  %d:%02d' % divmod(s, 60)) if s > 2 else ''))
            sys.stdout.flush()
            i += 1

    def __enter__(self):
        if TTY:
            self.thread = threading.Thread(target=self.run, daemon=True)
            self.thread.start()
        else:
            print('    %s ...' % self.text, flush=True)
        return self

    def __exit__(self, *a):
        self.end.set()
        if TTY:
            self.thread.join()
            clear()
            sys.stdout.flush()


class Bar:
    """Progress of a copy; without a known total just the amount."""

    def __init__(self, text, total):
        self.text, self.total, self.n = text, total, 0
        self.t0, self.shown = time.time(), 0
        if not TTY:
            print('    %s ...' % text, flush=True)

    def add(self, n):
        self.n += n
        now = time.time()
        if not TTY or now - self.shown < 0.1:
            return
        self.shown = now
        speed = self.n / max(now - self.t0, 0.1)
        part = min(self.n / self.total, 1) if self.total else 0
        w = 24
        bar = paint('36', FULL * int(w * part)) + dim(EMPTY * (w - int(w * part)))
        left = ''
        if self.total and now - self.t0 > 3 and self.n < self.total:
            left = '  %d:%02d left' % divmod(int((self.total - self.n) / speed), 60)
        clear()
        sys.stdout.write('  %s %s %3d%%  %s  %s/s%s' % (
            self.text, bar, 100 * part, size(self.n), size(speed), dim(left)))
        sys.stdout.flush()

    def done(self):
        clear()


def ask(question, yes=True):
    if not sys.stdin.isatty():
        return None
    a = input('  %s %s ' % (paint('36', '?'), question + (' [Y/n]' if yes else ' [y/N]')))
    a = a.strip().lower()
    return yes if not a else a in ('y', 'yes')


def sudo(*cmd, why):
    """Run a command as root on this PC, saying what for."""
    if os.getuid() != 0:
        if not shutil.which('sudo'):
            raise Stop('This needs root (%s) and there is no sudo:\n    %s'
                       % (why, ' '.join(cmd)))
        if subprocess.call(['sudo', '-n', 'true'], stderr=subprocess.DEVNULL):
            Spinner.paused = True
            time.sleep(0.2)
            note('sudo on this PC: %s' % why)
        cmd = ('sudo', '-p', '    password for %u: ', *cmd)
    try:
        return subprocess.call(cmd) == 0
    finally:
        Spinner.paused = False


# ---------- releases ----------

def fetch(url, timeout=30):
    r = urllib.request.Request(url, headers={'User-Agent': 'unoq-install'})
    return urllib.request.urlopen(r, timeout=timeout)


def api(path):
    """GitHub's API, or None: without a login it allows 60 calls an hour."""
    try:
        with fetch(API + path) as r:
            return json.load(r)
    except (OSError, ValueError):
        return None


def main_commit():
    # what git itself reads: has no limit
    with fetch(WEB + '.git/info/refs?service=git-upload-pack') as r:
        m = re.search(rb'([0-9a-f]{40}) refs/heads/main\n', r.read())
    if not m:
        raise Stop('%s has no branch main' % WEB)
    return m.group(1).decode()


def latest_tag():
    with fetch(WEB + '/releases/latest') as r:      # redirects to the release
        tag = r.geturl().rstrip('/').split('/')[-1]
    if not re.fullmatch(r'unoq-\d{8}-\d{6}-[0-9a-f]{7}', tag):
        raise Stop('no release at %s/releases' % WEB)
    return tag


def build_state(sha):
    """'running', 'failed' or None (can't tell) for the build of a commit."""
    d = api('/actions/runs?head_sha=%s&event=push' % sha)
    runs = [r for r in (d or {}).get('workflow_runs', [])
            if r.get('path') == '.github/workflows/build.yml']
    if not runs:
        return None
    if runs[0]['status'] != 'completed':
        return 'running'
    return 'built' if runs[0]['conclusion'] == 'success' else 'failed'


def choose_release(wait, yes):
    """The latest release; if the newest commit has none yet, its release,
    when the user wants to wait for it."""
    with Spinner('Looking for the latest release'):
        tag, sha = latest_tag(), main_commit()
    if tag.endswith(sha[:7]):
        ok('Latest release: %s' % bold(tag))
        return tag
    if not wait:
        ok('Latest release: %s' % bold(tag))
        note('commit %s is newer and has no release yet' % sha[:7])
        return tag
    note('Commit %s is newer than the latest release, %s' % (sha[:7], tag))
    state, errors = build_state(sha), 0
    # no terminal: wait, as with --yes
    if state != 'failed' and not yes and \
            ask('Do you want to wait for the new release?') is False:
        ok('Latest release: %s' % bold(tag))
        return tag
    t0 = asked = time.time()
    built = t0 if state == 'built' else None
    with Spinner('Waiting for the release of %s, about 15 minutes after its push'
                 % sha[:7]) as sp:
        while True:
            now = time.time()
            if now - asked > 90:
                asked, state = now, build_state(sha)
                if state == 'built':
                    built = built or now
            # built but not published for long: that won't come any more
            if state == 'failed' or now - t0 > 2700 or built and now - built > 300:
                break
            time.sleep(10)
            try:
                tag, new = latest_tag(), main_commit()
                errors = 0
            except OSError:
                errors += 1
                if errors > 10:
                    raise
                continue
            if tag.endswith(new[:7]):
                ok('Released: %s' % bold(tag))
                return tag
            if new != sha:
                sha, t0, asked, built = new, time.time(), 0, None
                sp.text = 'Waiting for the release of %s, a newer commit' % sha[:7]
    warn('Commit %s %s; taking the latest release' %
         (sha[:7], 'did not build' if state == 'failed' else 'got no release'))
    ok('Latest release: %s' % bold(tag))
    return tag


def checksum(tag):
    """The sha256 of a release, from the file next to it or GitHub's API."""
    try:
        with fetch('%s/releases/download/%s/%s.zip.sha256' % (WEB, tag, tag)) as r:
            m = re.match(rb'([0-9a-f]{64})\s', r.read(200))
        if m:
            return m.group(1).decode()
    except OSError:
        pass        # releases before 2027 have no such file
    for a in (api('/releases/tags/' + tag) or {}).get('assets', []):
        m = re.fullmatch(r'sha256:([0-9a-f]{64})', a.get('digest') or '')
        if a['name'] == tag + '.zip' and m:
            return m.group(1)
    raise Stop('GitHub gave no checksum for %s, so the download can\'t be checked. '
               'Please try again later.' % tag)


def download(tag, tmp):
    """Fetch and check a release: {'efi': path, 'base': path, 'id': build id}"""
    if TEST.get('release'):
        d = TEST['release']
        m = re.search(r'"(.*)"', open(d + '/buildid.c').read())
        return {'efi': d + '/efiboot.efi', 'base': d + '/base.tgz', 'id': m.group(1)}
    path = os.path.join(tmp, tag + '.zip')
    want = checksum(tag)
    h = hashlib.sha256()
    with fetch('%s/releases/download/%s/%s.zip' % (WEB, tag, tag)) as r, \
            open(path, 'wb') as f:
        bar = Bar('Downloading', int(r.headers.get('Content-Length') or 0))
        while True:
            b = r.read(1 << 18)
            if not b:
                break
            f.write(b)
            h.update(b)
            bar.add(len(b))
        bar.done()
    if h.hexdigest() != want:
        raise Stop('The download is damaged (wrong sha256). Please try again.')
    names = ('efiboot.efi', 'base.tgz', 'buildid.txt')
    with zipfile.ZipFile(path) as z:
        for n in names:
            z.extract(n, tmp)       # checks the CRC
    os.unlink(path)
    with open(tmp + '/buildid.txt') as f:
        buildid = f.read().strip()
    ok('Downloaded %s, sha256 is right' % size(bar.n))
    return {'efi': tmp + '/efiboot.efi', 'base': tmp + '/base.tgz',
            'id': buildid}


# ---------- the board, running unoq ----------

def console_dev():
    if 'tty' in TEST:
        return TEST['tty'] if os.path.exists(TEST['tty']) else None
    return next(iter(sorted(glob.glob('/dev/serial/by-id/usb-unoq_*-if00'))), None)


class Board:
    """The root shell on the USB console, and files over the cable's network."""

    def __init__(self):
        self.fd = None
        self.linked = False

    def open(self):
        dev = console_dev()
        if not dev:
            return False
        if not os.access(dev, os.R_OK | os.W_OK):
            real = os.path.realpath(dev)
            if not sudo('chown', str(os.getuid()), real, why='to open the board\'s console'):
                raise Stop('No access to %s' % real)
        con._quiet.clear()
        if 'tty' in TEST:
            self.fd = os.open(dev, os.O_RDWR | os.O_NOCTTY)
            con.tty.setraw(self.fd)
        else:
            self.fd = con.opendev(5)
        return True

    def close(self):
        if self.fd is not None:
            try:
                os.close(self.fd)
            except OSError:
                pass
        self.fd, self.linked = None, False

    def sh(self, cmd, timeout=60, check=True):
        log('board# ' + cmd)
        out, st = con.run(self.fd, cmd, timeout)
        log('[%s] %s' % (st, out))
        if check and st != 0:
            raise Stop('The board could not do this (%s):\n    %s\n%s' % (
                'no answer' if st is None else 'status %d' % st,
                cmd.strip().replace('\n', '\n    '), out.strip()))
        return out if check else (out, st)

    def word(self, cmd):
        """The last line it printed: the kernel's messages can come between."""
        return (self.sh(cmd).strip().splitlines() or [''])[-1].strip()

    def wait(self, secs):
        """Until the console answers after a reboot."""
        end = time.time() + secs
        while time.time() < end:
            try:
                if self.open():
                    if con.run(self.fd, 'true', 5)[1] == 0:
                        return True
            except (OSError, SystemExit):
                pass
            self.close()
            time.sleep(1)
        return False

    def reboot(self):
        try:
            con.run(self.fd, 'reboot', 5)
        except OSError:
            pass
        self.close()
        time.sleep(8)

    # --- network over the cable ---

    def iface(self):
        for f in glob.glob('/sys/class/net/*/address'):
            try:
                if open(f).read().strip() == PC_MAC:
                    return f.split('/')[4]
            except OSError:
                pass

    def connect(self, timeout):
        """A connection to nc on the board."""
        end = time.time() + timeout
        while True:
            try:
                if 'connect' in TEST:
                    time.sleep(2)       # QEMU accepts before the guest listens
                    return socket.create_connection((TEST['connect'], TEST.get('port', PORT)), 5)
                i = self.iface()
                if i:
                    s = socket.socket(socket.AF_INET6, socket.SOCK_STREAM)
                    s.settimeout(3)
                    try:
                        s.connect((BOARD_LL, PORT, 0, socket.if_nametoindex(i)))
                        return s
                    except OSError:
                        s.close()
            except OSError:
                pass
            if time.time() > end:
                return None
            time.sleep(0.3)

    def link(self):
        """Makes sure this PC reaches the board over the cable."""
        if self.linked:
            return
        for fix in (False, True):
            if fix:
                i = self.iface()
                if not i:
                    raise Stop('This PC shows no network interface for the board '
                               '(driver cdc_ncm).')
                if shutil.which('nmcli'):       # it keeps taking the address away
                    sudo('nmcli', 'device', 'set', i, 'managed', 'no',
                         why='to set up the network to the board')
                sudo('ip', 'link', 'set', i, 'up', why='to set up the network to the board')
                sudo('ip', '-6', 'addr', 'replace', PC_LL + '/64', 'dev', i, 'nodad',
                     why='to set up the network to the board')
            data = os.urandom(4096)
            if self._send([data], '/tmp/.link', 6 if not fix else 20) == \
                    hashlib.sha256(data).hexdigest():
                self.sh('rm /tmp/.link')
                self.linked = True
                return
        raise Stop('This PC can\'t reach the board over the cable\'s network. '
                   'Is a firewall blocking it?')

    def _nc(self):
        # only on the cable: never offer a backup to the Wi-Fi
        return 'nc -n -N -l %s %d' % (
            TEST.get('listen') or '-6 %s%%ecm0' % BOARD_LL, PORT)

    def _pair(self, cmd, talk, connect_timeout):
        """cmd on the board, talk(socket) here, both at once."""
        res = {}
        log('board# ' + cmd)

        def board():
            try:
                res['r'] = con.run(self.fd, cmd, 7200)
            except BaseException as e:
                res['e'] = e
        t = threading.Thread(target=board, daemon=True)
        t.start()
        s = self.connect(connect_timeout)
        if s is None:
            os.write(self.fd, b'\x03')      # nc would wait for ever
            t.join(5)
            if t.is_alive():
                raise Stop('The board\'s console does not answer any more.')
            return None
        try:
            with s:
                s.settimeout(120)
                talk(s)
        except OSError as e:
            raise Stop('The connection to the board broke: %s' % e)
        t.join(600)
        if 'r' not in res:
            raise Stop('The board\'s console went away: %s' % res.get('e', 'no answer'))
        log('[%s] %s' % (res['r'][1], res['r'][0]))
        return res['r']

    def _send(self, chunks, remote, connect_timeout=30):
        def talk(s):
            for c in chunks:
                s.sendall(c)
            s.shutdown(socket.SHUT_WR)
            while s.recv(4096):
                pass
        r = self._pair('%s </dev/null >%s; echo; sha256 -q %s' %
                       (self._nc(), remote, remote), talk, connect_timeout)
        return r and (r[0].strip().splitlines() or [''])[-1].strip()

    def put(self, local, remote, text):
        self.link()
        h = hashlib.sha256()
        bar = Bar(text, os.path.getsize(local))

        def chunks():
            with open(local, 'rb') as f:
                while True:
                    b = f.read(1 << 18)
                    if not b:
                        return
                    h.update(b)
                    yield b
                    bar.add(len(b))
        got = self._send(chunks(), remote)
        bar.done()
        if got != h.hexdigest():
            raise Stop('%s arrived damaged on the board (%s)' % (remote, got))

    def put_text(self, text, remote):
        self.link()
        b = text if isinstance(text, bytes) else text.encode()
        if self._send([b], remote) != hashlib.sha256(b).hexdigest():
            raise Stop('%s arrived damaged on the board' % remote)

    def push(self, path, cmd, want, total, text):
        """A file of a backup, unpacked, into a command on the board."""
        self.link()
        bar = Bar(text, total)

        def talk(s):
            for c in unpacked(path):
                s.sendall(c)
                bar.add(len(c))
            s.shutdown(socket.SHUT_WR)
            while s.recv(4096):
                pass
        # names of its own: a backup of / has pull()'s in its /tmp
        r = self._pair('''cd /tmp; rm -f .ph .ps .pr; mkfifo .ph
sha256 -q <.ph >.ps &
%s </dev/null | tee .ph | (%s; echo $? >/tmp/.pr)
wait; echo; echo "sum $(cat .ps) $(cat .pr)"; rm -f .ph .ps .pr''' % (self._nc(), cmd), talk, 30)
        bar.done()
        m = re.search(r'^sum ([0-9a-f]{64}) (\d+)', r[0] if r else '', re.M)
        if not m or m.group(1) != want or m.group(2) != '0':
            raise Stop('%s did not get onto the board in one piece:\n%s' % (
                os.path.basename(path), r[0].strip() if r else 'no connection'))

    def pull(self, cmd, path, total, text):
        """The output of a command on the board, compressed into a file here.
        Returns (file, bytes, first MB)."""
        self.link()
        if shutil.which('zstd'):
            path, pack = path + '.zst', ['zstd', '-q', '-T0', '-3', '-f', '-o', path + '.zst']
            test = ['zstd', '-q', '-t', path]
        else:
            path, pack = path + '.gz', ['gzip', '-1', '-c']
            test = ['gzip', '-t', path]
        h, first = hashlib.sha256(), bytearray()
        bar = Bar(text, total)
        out = None if pack[0] == 'zstd' else open(path, 'wb')
        p = subprocess.Popen(pack, stdin=subprocess.PIPE, stdout=out)

        def talk(s):
            while True:
                b = s.recv(1 << 18)
                if not b:
                    return
                h.update(b)
                if len(first) < 1 << 20:
                    first.extend(b)
                p.stdin.write(b)
                bar.add(len(b))
        try:
            r = self._pair('''cd /tmp; rm -f .h .s .r; mkfifo .h
sha256 -q <.h >.s &
(cd /; %s; echo $? >/tmp/.r) | tee .h | %s
wait; echo; echo "sum $(cat .s) $(cat .r)"; rm -f .h .s .r''' % (cmd, self._nc()), talk, 30)
        finally:
            try:
                p.stdin.close()
            except OSError:
                pass
            rc = p.wait()
            if out:
                out.close()
        bar.done()
        if rc:
            raise Stop('%s failed; is the disk full?' % pack[0])
        m = re.search(r'^sum ([0-9a-f]{64}) (\d+)', r[0] if r else '', re.M)
        if not m or m.group(1) != h.hexdigest():
            raise Stop('The backup does not match what the board sent. Nothing was changed.')
        said = re.findall(r'^pax: .*', r[0], re.M)
        # nothing to save in a socket; the others just happen on a running system
        said = [l for l in said if 'cannot archive a socket' not in l]
        moved = [l for l in said if 'changed size' in l or
                 re.search(r'Unable to (open|access) .*No such file', l)]
        if len(moved) < len(said) or m.group(2) != '0' and 'pax: ' not in r[0]:
            raise Stop('The board could not read everything for the backup:\n%s\n'
                       'Nothing was changed.' % r[0].strip())
        for l in moved:
            warn('Changed while it was copied: %s' % l[5:])
        with Spinner('Checking %s' % os.path.basename(path)):
            if subprocess.call(test):
                raise Stop('%s can\'t be read back.' % path)
        with open(os.path.join(os.path.dirname(path), 'SHA256.stream'), 'a') as f:
            f.write('%s  %s\n' % (h.hexdigest(), os.path.basename(path).rsplit('.', 1)[0]))
        return path, bar.n, bytes(first[:1 << 20])


def unpacked(path):
    """What is in a .zst or .gz, in pieces."""
    tool = 'zstd' if path.endswith('.zst') else 'gzip'
    if not shutil.which(tool):
        raise Stop('Please install %s: the backup is packed with it.' % tool)
    p = subprocess.Popen([tool, '-dc', path], stdout=subprocess.PIPE)
    try:
        yield from iter(lambda: p.stdout.read(1 << 18), b'')
    finally:
        p.stdout.close()
        rc = p.wait()
    if rc:
        raise Stop('%s can\'t be unpacked.' % path)


def backup_dir(opt, kind, need):
    """A new private directory, on a disk with enough room."""
    top = os.path.abspath(os.path.expanduser(opt.backup))
    os.makedirs(top, exist_ok=True)
    free = shutil.disk_usage(top).free
    if free < need:
        raise Stop('The backup may need %s, and %s has %s free. '
                   'Choose another place with --backup DIR.' % (size(need), top, size(free)))
    d = os.path.join(top, time.strftime('%Y%m%d-%H%M%S-') + kind)
    os.mkdir(d, 0o700)      # it holds passwords and keys
    return d


RESTORE_FILES = '''Backup of an UNO Q running unoq ({old}), made {date}
before {why}.

root.tar  everything on /
home.tar  everything on /home, on a board where that is a partition of its own
esp.img   the boot partition ({disk}i)

All of it back, onto a board that still starts (files added since then stay):
    curl -fsSL https://raw.githubusercontent.com/{repo}/main/install.sh |
        bash -s -- --restore {dir}

One file back, with arduq (NAME as "tar -t" lists it, it starts with ./):
    {cat} root.tar.{ext} | tar -xO NAME > file && arduq put file /where/it/was

The boot partition holds the kernels; good.efi is the one that starts. A board
that doesn't start at all needs Arduino's flasher and then the installer again.
'''

RESTORE_IMAGE = '''The whole eMMC of an UNO Q ({what}), made {date}
before unoq was installed. {bytes} bytes, sha256 in SHA256.stream.

To put Arduino's Linux back without your files, use Arduino's own tool:
https://docs.arduino.cc/tutorials/uno-q/update-image/

To put exactly this image back:
1. Unpack it: {cat} emmc.img.{ext} > emmc.img
2. Unplug the board, bridge the flash-mode (EDL) pins as Arduino's page shows,
   plug it in again. lsusb then lists 05c6:9008.
3. Get qdl (https://github.com/linux-msm/qdl) and prog_firehose_ddr.elf, which is
   in Arduino's image; write this into rawprogram.xml:
   <?xml version="1.0" ?>
   <data>
     <program SECTOR_SIZE_IN_BYTES="512" filename="emmc.img" label="emmc"
       num_partition_sectors="{sectors}" physical_partition_number="0"
       start_sector="0" />
   </data>
4. qdl --storage emmc prog_firehose_ddr.elf rawprogram.xml
'''


def write_restore(d, text, path, **kw):
    ext = path.rsplit('.', 1)[1]
    with open(d + '/RESTORE.txt', 'w') as f:
        f.write(text.format(repo=REPO, dir=shlex.quote(d), ext=ext, disk=DISK,
                            date=time.strftime('%Y-%m-%d %H:%M'),
                            cat='zstdcat' if ext == 'zst' else 'zcat', **kw))


# ---------- update ----------

def room(b, need, what):
    free = int(b.word("df -k / | awk 'END { print $4 }'")) * 1024
    if free < need:
        raise Stop('%s needs %s free on the board, and / has %s. %s' %
                   (what, size(need), size(free), UNTOUCHED))


def backup_files(b, opt, old, why):
    b.link()
    used = {}
    for l in b.sh('df -k / /home').splitlines():
        m = re.match(r'(/dev/\S+)\s+(\d+)\s+(\d+)\s+.*\s(/\S*)$', l)
        if m:
            used[m.group(4)] = int(m.group(3)) * 1024
    if '/' not in used:
        raise Stop('/ is not on the board\'s disk.')
    d = backup_dir(opt, 'files', sum(used.values()) + (600 << 20))
    total = 0
    for mnt, name in (('/', 'root'), ('/home', 'home')):
        if mnt in used:
            path, n, _ = b.pull('cd %s && pax -w -x pax -X .' % mnt, '%s/%s.tar' % (d, name),
                                used[mnt], 'Copying %-5s' % mnt)
            total += n
    b.sh('sync')
    _, n, _ = b.pull('dd if=/dev/r%si bs=1m 2>/dev/null' % DISK, d + '/esp.img',
                     512 << 20, 'Copying boot ')
    write_restore(d, RESTORE_FILES, path, old=old, why=why)
    ok('Backup of %s in %s' % (size(total + n), bold(d)))
    return d


def update_backups(top):
    '''The finished ones, oldest first.  RESTORE.txt is written last.'''
    return [d for d in sorted(glob.glob(glob.escape(top) + '/*-files'))
            if re.fullmatch(r'\d{8}-\d{6}-files', os.path.basename(d)) and
            not os.path.islink(d) and os.path.exists(d + '/RESTORE.txt')]


def tidy_backups(opt):
    top = os.path.abspath(os.path.expanduser(opt.backup))
    if opt.keep:
        for d in update_backups(top)[:-opt.keep]:
            shutil.rmtree(d)
            note('old backup deleted: %s' % d)
    used = sum(os.lstat(os.path.join(p, f)).st_size
               for p, _, files in os.walk(top) for f in files)
    note('%s holds %s of backups%s' % (top, size(used),
         '' if opt.keep else '; --keep N deletes old ones'))


def undo(b):
    '''The old programs back, from what unpack.sh saved.'''
    with Spinner('Putting the old programs back'), Critical():
        send_unpack(b)
        said = b.sh('ksh /tmp/unpack.sh -u && rm -f /tmp/unpack.sh /tmp/base.tgz /tmp/unoq.efi',
                    600)
        b.sh('mdel -i /dev/%si ::/EFI/unoq/try </dev/null 2>/dev/null; sync' % DISK, check=False)
    for f in re.findall(r'^keep (/.*?)\r?$', said, re.M):
        note('edited since, left as it is: %s' % f)
    set_state('The board has its old programs and its old kernel.')
    ok('The old programs are back')


def send_unpack(b):
    with open(os.path.join(os.path.dirname(os.path.abspath(__file__)), 'unpack.sh'), 'rb') as f:
        b.put_text(f.read(), '/tmp/unpack.sh')


def finish(b):
    '''The running kernel and its programs are good: no way back needed.'''
    with Spinner('Making it the default'), Critical():
        promote(b)
        b.sh('rm -f /var/unoq-old/ready; rm -rf /var/unoq-old; sync', 120)
    set_state('The update is complete.')


def unfinished(b, old):
    '''An update that lost the board half-way: finish or undo it.'''
    st = b.word('cd /var/unoq-old 2>/dev/null || { echo none; exit 0; }; '
                '[ -f ready ] || { echo early; exit 0; }; '
                '[ -f tried ] && echo "tried $(cat id)" || echo ready')
    if st == 'none':
        return
    warn('The last update was interrupted')
    if st == 'tried ' + old:
        finish(b)
        ok('%s had started well and is the default now' % bold(old))
    else:
        undo(b)


def trial(b, want):
    '''Start the kernel in unoq.efi once.  None if it is good, else what is
    wrong; the board then runs the old one.'''
    with Spinner('Starting the new kernel, once'):
        b.reboot()
        up = b.wait(300)
    if not up:
        warn('The board did not come back within 5 minutes. Please unplug it and plug it '
             'in again: it then starts the old kernel.')
        with Spinner('Waiting for the board'):
            up = b.wait(900)
        if not up:
            raise Stop('The board does not answer. When it does again, start the installer: '
                       'it puts the old programs back.')
    now = b.word('uname -v')
    if now != want:
        return 'The new kernel did not start; the board runs %s.' % now
    if not on_disk(b):
        with Spinner('The new kernel did not find the disk, starting the old one'):
            b.reboot()
            up = b.wait(300)
        if not up or not on_disk(b):
            raise Stop('The new kernel did not find the disk, and the old one does not '
                       'answer. Reset the board and start the installer again.')
        return 'The new kernel did not find the disk.'


def arm(b, efi):
    '''Have the loader start this file on the board once.'''
    b.sh('''set -e; E=/dev/%si
mcopy -D o -o -i $E %s ::/EFI/unoq/unoq.efi </dev/null
sync; [ ! -d /var/unoq-old ] || : >/var/unoq-old/tried
: >/tmp/try; mcopy -D o -o -i $E /tmp/try ::/EFI/unoq/try </dev/null
rm %s; sync''' % (DISK, efi, efi), 300)


def update(b, rel, old, opt):
    with tarfile.open(rel['base']) as t:
        unpacked_size = sum(m.size for m in t)
    # both archives, and the new files next to the old ones
    room(b, os.path.getsize(rel['base']) + os.path.getsize(rel['efi']) + unpacked_size +
         (32 << 20), 'The update')
    head('Backup')
    d = backup_files(b, opt, old, 'the update to ' + rel['id'])

    head('Update')
    b.put(rel['base'], '/tmp/base.tgz', 'Sending the system')
    b.put(rel['efi'], '/tmp/unoq.efi', 'Sending the kernel')
    send_unpack(b)
    set_state('The update is not complete. Start the installer again: it puts the board '
              'right.\n    Backup: %s' % d)
    try:
        with Spinner('Installing the system'), Critical():
            said = b.sh('ksh /tmp/unpack.sh /tmp/base.tgz %s && rm /tmp/unpack.sh' %
                        shlex.quote(rel['id']), 600)
            kept = re.findall(r'^keep (/.*?)\r?$', said, re.M)
            new = re.findall(r'^new (/.*?)\r?$', said, re.M)
            step('unpacked')
            out, st = b.sh('unoq-verify', 300, check=False)
            # the user's files differ from the release, and should
            bad = set(re.findall(r'^differs: (.*?)\r?$', out, re.M)) - set(kept)
            if st != 0 and (bad or 'files checked' not in out):
                raise Stop('The files on the board differ from the release:\n%s' % out.strip())
            arm(b, '/tmp/unoq.efi')
        ok('System installed and checked')
        for f in kept:
            note('left as you had it: %s' % f)
        for f in new:
            note('the release changed that one too, its version is in %s' % f)
        wrong = trial(b, rel['id'])
        if wrong:
            raise Stop(wrong)
    except Stop as e:
        if b.fd is None:
            raise
        line(BAD, '31', str(e))
        undo(b)
        raise Stop('Not updated; the board is as it was before.\n    Backup: %s' % d)
    step('tried')
    finish(b)
    ok('%s runs and is the default now' % bold(rel['id']))
    tidy_backups(opt)


# ---------- a backup back onto the board ----------

def restore(b, old, opt):
    src = os.path.abspath(os.path.expanduser(opt.restore))
    head('Restore')
    files = {}
    for n in ('root.tar', 'home.tar', 'esp.img'):
        for ext in ('.zst', '.gz'):
            if os.path.exists('%s/%s%s' % (src, n, ext)):
                files[n] = '%s/%s%s' % (src, n, ext)
    if os.path.exists(src + '/emmc.img.zst') or os.path.exists(src + '/emmc.img.gz'):
        raise Stop('That is an image of the whole eMMC; the board has to be in flash mode '
                   'for it. %s/RESTORE.txt says how.' % src)
    try:
        with open(src + '/RESTORE.txt') as f:
            m = re.match(r'Backup of an UNO Q running unoq \((.*?)\), made (.*)', f.read())
        with open(src + '/SHA256.stream') as f:
            sums = {l.split()[1]: l.split()[0] for l in f if len(l.split()) == 2}
    except OSError:
        m = None
    if not m or 'root.tar' not in files or 'esp.img' not in files:
        raise Stop('%s is not a complete backup of an update.' % src)
    total = {}
    for n, path in files.items():
        h, total[n] = hashlib.sha256(), 0
        with Spinner('Checking %s' % n):
            try:
                for c in unpacked(path):
                    h.update(c)
                    total[n] += len(c)
            except Stop as e:
                raise Stop('%s %s' % (e, UNTOUCHED))
        if h.hexdigest() != sums.get(n):
            raise Stop('%s is damaged. %s' % (path, UNTOUCHED))
    want = m.group(1)
    ok('Backup of %s, made %s, is in order' % (bold(want), m.group(2)))
    separate = ' on /home ' in b.sh('mount')
    if 'home.tar' in files and not separate:
        note('/home was a partition of its own; its files go into the /home there is now')
    warn('Every file in the backup replaces the one on the board. Files added since stay.')
    if not opt.yes and not ask('Put it back?', False):
        raise Stop(UNTOUCHED if sys.stdin.isatty() else
                   'There is no terminal to ask on; --yes restores without asking.')
    room(b, total['esp.img'] + max(total['root.tar'] // 10, 64 << 20), 'Restoring')
    note('What is on the board now is backed up first')
    d = backup_files(b, opt, old, 'restoring ' + os.path.basename(src))
    set_state('The backup is only partly on the board. Start the same command again.\n'
              '    What was there before: %s' % d)
    with Critical():
        b.push(files['esp.img'], 'cat >/var/unoq-esp.img', sums['esp.img'],
               total['esp.img'], 'Sending boot ')
        for n, mnt in (('root.tar', '/'), ('home.tar', '/home')):
            if n in files:
                b.push(files[n], 'cd %s && pax -r -pe' % mnt, sums[n], total[n],
                       'Writing %-5s' % mnt)
        with Spinner('Writing the kernel'):
            b.sh('''set -e; rm -rf /var/unoq-old
mcopy -o -i /var/unoq-esp.img ::/EFI/unoq/good.efi /var/unoq.efi </dev/null
rm /var/unoq-esp.img; sync''', 300)
            arm(b, '/var/unoq.efi')
    wrong = trial(b, want)
    if wrong:
        raise Stop('%s\n    The files are restored, the kernel is the one from before.\n'
                   '    What was there before: %s' % (wrong, d))
    finish(b)
    set_state('The backup is restored.')
    ok('The backup is back, and %s runs' % bold(want))


def promote(b):
    b.sh('''set -e; E=/dev/%si
mcopy -o -i $E ::/EFI/unoq/unoq.efi /tmp/u.efi </dev/null
mcopy -D o -o -i $E /tmp/u.efi ::/EFI/unoq/good.efi </dev/null
rm /tmp/u.efi; sync''' % DISK, 300)


def on_disk(b):
    return bool(re.search(r'^/dev/%sa on / ' % DISK, b.sh('mount'), re.M))


# ---------- fresh install, first half: Arduino's Linux over adb ----------

class Stock:
    def __init__(self, serial):
        self.serial = serial
        self.password = None

    def adb(self, *a, **kw):
        return subprocess.run(['adb', '-s', self.serial, *a], stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT, universal_newlines=True, **kw)

    def sh(self, cmd, check=True):
        log('adb$ ' + cmd)
        r = self.adb('shell', cmd, stdin=subprocess.DEVNULL)
        if check and r.returncode:
            raise Stop('The board could not do this:\n    %s\n%s' % (cmd, r.stdout.strip()))
        return r.stdout.strip()

    def root(self, cmd, check=True):
        """As root; the password goes over stdin, never into a command line."""
        log('adb# ' + cmd)
        if self.password is None:
            c, inp = 'sudo -n sh -c %s' % shlex.quote(cmd), None
        else:
            c, inp = "sudo -S -p '' sh -c %s" % shlex.quote(cmd), self.password + '\n'
        r = self.adb('shell', c, input=inp or '')
        if check and r.returncode:
            raise Stop('The board could not do this as root:\n    %s\n%s' %
                       (cmd, r.stdout.strip()))
        return r

    def login(self):
        if self.root('true', check=False).returncode == 0:
            return
        if not sys.stdin.isatty():
            raise Stop('sudo on the board wants a password, and there is no terminal to ask on.')
        note('sudo on the board needs the password you chose in Arduino App Lab')
        for _ in range(3):
            self.password = getpass.getpass('    password on the board: ')
            if self.root('true', check=False).returncode == 0:
                return
            warn('That was not it')
        raise Stop('No root on the board. If it has no password yet, set one:\n'
                   '    adb shell      then: passwd')


def find_stock():
    """The one UNO Q with Arduino's Linux, or None."""
    if not shutil.which('adb'):
        for f in glob.glob('/sys/bus/usb/devices/*/idVendor'):
            if open(f).read().strip() == '2341':
                raise Stop('An Arduino board is plugged in, but talking to it needs adb.\n'
                           '    Install it (package adb, android-tools or '
                           'android-tools-adb) and start again.')
        return None
    r = subprocess.run(['adb', 'devices'], stdout=subprocess.PIPE,
                       stderr=subprocess.DEVNULL, universal_newlines=True)
    found = []
    for l in r.stdout.splitlines()[1:]:
        f = l.split()
        if len(f) < 2:
            continue
        if f[1] == 'device':
            s = Stock(f[0])
            if 'arduino,imola' in s.sh("tr '\\0' ' ' </proc/device-tree/compatible", False):
                found.append(s)
        elif f[1] in ('unauthorized', 'offline') or f[1] == 'no':
            warn('adb can\'t use %s: %s' % (f[0], ' '.join(f[1:])))
    if len(found) > 1:
        raise Stop('More than one UNO Q is plugged in. Leave only the one to install.')
    return found[0] if found else None


def entry(opts):
    return 'title   unoq\nefi     /EFI/unoq/good.efi\noptions %s\n' % opts


LOADER = 'default unoq.conf\ntimeout 0\n'


def boot_from_stock(s, rel, tmp):
    """Start unoq once, from memory.  Its loader puts loader.conf back before
    the kernel runs, so that any reset gives Arduino's Linux again."""
    s.login()
    for n, label in ((67, 'efi'), (68, 'rootfs'), (69, 'userdata')):
        got = s.sh('sed -n s/^PARTNAME=//p /sys/class/block/mmcblk0p%d/uevent' % n, False)
        if got != label:
            raise Stop('Partition %d of the board is "%s", not "%s". This is not the layout '
                       'the installer knows; nothing was changed.' % (n, got, label))
    esp = s.root('findmnt -rno TARGET /dev/mmcblk0p67 | head -1').stdout.strip().splitlines()
    esp = esp[-1].strip() if esp else ''
    if not esp.startswith('/'):
        raise Stop('The board\'s boot partition is not mounted.')
    E = shlex.quote(esp)
    conf = s.root('cat %s/loader/loader.conf' % E).stdout
    free = int(s.root('df -Pk %s | tail -1' % E).stdout.split()[-3]) * 1024
    if free < 2 * os.path.getsize(rel['efi']) + (16 << 20):
        raise Stop('The board\'s boot partition has only %s free.' % size(free))
    if 'unoq.conf' in conf:
        raise Stop('loader.conf on the board already names unoq. Reset the board once '
                   'and start again.')
    with Spinner('Sending unoq to the board'):
        s.sh('rm -rf /tmp/unoq-install && mkdir /tmp/unoq-install')
        files = {'unoq.conf': entry(BOOTOPTS + ' oneshot'), 'loader.conf': LOADER}
        for n, t in files.items():
            with open(os.path.join(tmp, n), 'w') as f:
                f.write(t)
        for p in [rel['efi']] + [os.path.join(tmp, n) for n in files]:
            r = s.adb('push', p, '/tmp/unoq-install/')
            if r.returncode:
                raise Stop('adb push failed:\n' + r.stdout)
        # loader.conf last: only with everything in place does it start unoq
        s.root('''set -e; cd /tmp/unoq-install; E=%s
mkdir -p $E/EFI/unoq $E/loader/entries
cp $E/loader/loader.conf $E/EFI/unoq/loader.conf.orig
cp efiboot.efi $E/EFI/unoq/good.efi
cp unoq.conf $E/loader/entries/unoq.conf
rm -f $E/EFI/unoq/try $E/EFI/unoq/installing; sync
echo "%s  $E/EFI/unoq/good.efi" | sha256sum -c --quiet
cp loader.conf $E/loader/loader.conf; sync''' % (E, file_sha(rel['efi'])))
    set_state('The board starts unoq from memory once; after that a reset brings '
              'Arduino\'s Linux back. Nothing of it was overwritten.')
    with Spinner('Starting unoq from memory (nothing is overwritten yet)'):
        s.root('systemctl reboot || reboot', check=False)
        time.sleep(8)
        b = Board()
        up = b.wait(240)
    if not up:
        raise Stop('unoq did not come up. Unplug the board and plug it in again: '
                   'it starts Arduino\'s Linux as before.')
    if b.word('uname -v') != rel['id']:
        raise Stop('The board started something else than the release.')
    ok('unoq runs from memory')
    return b


def file_sha(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        for c in iter(lambda: f.read(1 << 20), b''):
            h.update(c)
    return h.hexdigest()


# ---------- fresh install, second half: from unoq's ramdisk ----------

class Gpt:
    """The board's partition table, from the first MB of its disk."""

    def __init__(self, hdr, entries):
        """the header's sector, and entries(sector, bytes) to read the rest"""
        self.hdr = bytearray(hdr[:512])
        if self.hdr[:8] != b'EFI PART':
            raise Stop('The board\'s disk has no GPT.')
        self.hlen, = struct.unpack_from('<I', self.hdr, 12)
        me, other = struct.unpack_from('<QQ', self.hdr, 24)
        lba, self.n, self.esz, crc = struct.unpack_from('<QIII', self.hdr, 72)
        if not 92 <= self.hlen <= 512 or self.esz != 128 or not 0 < self.n <= 1024 or \
                self.crc(self.hdr) != struct.unpack_from('<I', self.hdr, 16)[0]:
            raise Stop('The board\'s partition table is damaged.')
        self.ents = bytearray(entries(lba, self.n * self.esz))
        if binascii.crc32(self.ents) != crc:
            raise Stop('The board\'s partition table is damaged.')
        # from the copy at the end: the main one is at the usual place
        self.alt, self.lba = (other, lba) if me == 1 else (me, 2)

    @classmethod
    def first(cls, head):
        """from the first sectors of the disk"""
        return cls(head[512:1024], lambda lba, n: head[lba * 512:lba * 512 + n])

    def crc(self, hdr):
        h = bytearray(hdr[:self.hlen])
        h[16:20] = bytes(4)
        return binascii.crc32(h)

    def part(self, i):
        """(type, first sector, sectors, name) of partition i"""
        e = self.ents[(i - 1) * self.esz:i * self.esz]
        a, z = struct.unpack_from('<QQ', e, 32)
        return bytes(e[:16]), a, z - a + 1, e[56:128].decode('utf-16le').rstrip('\0')

    def settype(self, i, guid):
        self.ents[(i - 1) * self.esz:(i - 1) * self.esz + 16] = guid

    def merge(self, i, j):
        """partition i takes over j, which must follow it on the disk"""
        _, a, n, _ = self.part(i)
        _, b, m, _ = self.part(j)
        if a + n != b:
            raise Stop('Partitions %d and %d of the board are not next to each other.' % (i, j))
        struct.pack_into('<Q', self.ents, (i - 1) * self.esz + 40, b + m - 1)
        self.ents[(j - 1) * self.esz:j * self.esz] = bytes(self.esz)

    def images(self):
        """[(sector, bytes)]: the copy at the end first, then the main one"""
        pad = bytes(-len(self.ents) % 512)
        n = (len(self.ents) + len(pad)) // 512
        out = []
        for me, other, lba in ((self.alt, 1, self.alt - n), (1, self.alt, self.lba)):
            h = bytearray(self.hdr)
            struct.pack_into('<QQ', h, 24, me, other)
            struct.pack_into('<Q', h, 72, lba)
            struct.pack_into('<I', h, 88, binascii.crc32(self.ents))
            struct.pack_into('<I', h, 16, self.crc(h))
            out += [(lba, bytes(self.ents) + pad), (me, bytes(h))]
        return out


def sectors(b, lba, n):
    out = b.sh('dd if=/dev/r%sc bs=512 skip=%d count=%d 2>/dev/null | b64encode x' %
               (DISK, lba, n))
    m = re.search(r'begin-base64 \d+ x\n(.*?)\n====', out, re.S)
    if not m:
        raise Stop('Can\'t read the board\'s partition table.')
    return binascii.a2b_base64(m.group(1))


def disk_size(b):
    return int(re.search(r'total sectors: (\d+)', b.sh('disklabel %s' % DISK)).group(1))


def read_gpt(b):
    try:
        g = Gpt.first(sectors(b, 0, 128))
    except Stop:
        # interrupted while the main one was written: the copy is complete
        g = Gpt(sectors(b, disk_size(b) - 1, 1),
                lambda lba, n: sectors(b, lba, (n + 511) // 512)[:n])
    # Arduino's layout, or ours with 69 merged into 68
    for i, names in ((67, ('efi',)), (68, ('rootfs',)), (69, ('userdata', ''))):
        if g.n < i or g.part(i)[3] not in names:
            raise Stop('The board\'s partitions are not the ones the installer knows.')
    return g


def is_stock(g):
    return all(g.part(i)[0] in LINUX_GUIDS for i in (68, 69))


def esp_of(b):
    '''The letter the boot partition has now: it moves with the label.'''
    for l in b.sh('disklabel %s 2>/dev/null' % DISK).splitlines():
        m = re.match(r'\s+([a-p]):\s+(\d+)\s+(\d+)\s+(\S+)', l)
        if m and m.group(4) == 'MSDOS':
            return '/dev/%s%s' % (DISK, m.group(1)), m
    # more partitions than letters: the kernel gave it none
    return None, None


def esp_dev(b, g):
    '''The boot partition for mtools, with or without a letter.'''
    dev, m = esp_of(b)
    start = g.part(67)[1]
    if dev and int(m.group(3)) == start:
        return dev
    return '/dev/%sc@@%d' % (DISK, start * 512)


def interrupted(b, g):
    '''How far an install got that was interrupted:
    None    there was none
    'boot'  the boot partition was prepared, Arduino's Linux is whole
    'disk'  the disk was being written
    'done'  the system on the disk is complete, but the board runs from memory'''
    E = esp_dev(b, g)
    if b.sh('mdir -b -i %s ::/EFI/unoq/installing </dev/null' % E, check=False)[1] != 0:
        return None
    if is_stock(g):
        return 'boot'
    conf = b.sh('mtype -i %s ::/loader/entries/unoq.conf </dev/null' % E)
    return 'done' if re.search(r'^options .*\broot=', conf, re.M) else 'disk'


def install(b, rel, opt, got):
    '''The disk is not in use: unoq runs from memory.  got: see interrupted()'''
    if re.search(r'^/dev/%s' % DISK, b.sh('mount'), re.M):
        raise Stop('The board\'s disk is in use; reset the board and start again.')
    g = read_gpt(b)
    secs = disk_size(b)
    E = esp_dev(b, g)
    if got == 'boot':
        # as it was, so that the backup starts Arduino's Linux
        b.sh('''set -e; E=%s
mcopy -n -o -i $E ::/EFI/unoq/loader.conf.stock /tmp/stock.conf </dev/null
mcopy -D o -o -i $E /tmp/stock.conf ::/loader/loader.conf </dev/null
mdel -i $E ::/EFI/unoq/installing </dev/null; sync''' % E)
    if got != 'disk':
        head('Backup')
        d = backup_dir(opt, 'emmc', secs * 512)
        path, n, first = b.pull('dd if=/dev/r%sc bs=1m 2>/dev/null' % DISK, d + '/emmc.img',
                                secs * 512, 'Copying the eMMC')
        if n != secs * 512:
            raise Stop('The backup has %d bytes, the disk %d. Nothing was changed.'
                       % (n, secs * 512))
        g = Gpt.first(first)
        write_restore(d, RESTORE_IMAGE, path, bytes=n, sectors=secs,
                      what='unoq' if got == 'done' else 'Arduino\'s Linux')
        ok('Backup of the whole eMMC (%s, packed %s) in %s' %
           (size(n), size(os.path.getsize(path)), bold(d)))

    head('Install')
    _, esp0, espn, _ = g.part(67)
    # one file system over Arduino's two, unless an interrupted install has
    # merged them already
    _, root0, rootn, _ = g.part(68)
    old = []
    if g.part(69)[2] > 1:
        _, data0, datan, _ = g.part(69)
        g.merge(68, 69)
        rootn += datan
        old = [data0]
    b.put(rel['base'], '/tmp/base.tgz', 'Sending the system')
    b.put(rel['efi'], '/tmp/unoq.efi', 'Sending the kernel')
    b.put_text(entry(BOOTOPTS), '/tmp/unoq.conf')
    b.put_text(LOADER, '/tmp/loader.conf')
    g.settype(68, OPENBSD_GUID)
    table = g.images()
    for i, (sec, data) in enumerate(table):
        b.put_text(data, '/tmp/gpt%d' % i)
    again = 'Start the installer again: it goes on from here, also after a reset.'
    with Spinner('Preparing the boot partition'), Critical():
        # Before anything of Arduino's Linux goes, every start has to be unoq,
        # from memory until the system on the disk is complete.  loader.conf is
        # last: until then a reset gives Arduino's Linux.  "installing" lets the
        # installer go on.
        b.sh('''set -e; E=%s; C="mcopy -D o -o -i $E"; : >/tmp/installing
if [ "%s" != disk ]; then
	mcopy -n -o -i $E ::/loader/loader.conf /tmp/stock.conf </dev/null
	$C /tmp/stock.conf ::/EFI/unoq/loader.conf.stock </dev/null
fi
$C /tmp/unoq.efi ::/EFI/unoq/unoq.efi </dev/null
$C /tmp/unoq.efi ::/EFI/unoq/good.efi </dev/null
$C /tmp/unoq.conf ::/loader/entries/unoq.conf </dev/null
$C /tmp/loader.conf ::/EFI/unoq/loader.conf.orig </dev/null
$C /tmp/installing ::/EFI/unoq/installing </dev/null
rm /tmp/unoq.efi; sync''' % (E, got), 300)
        step('boot-files')
        set_state('The board now starts unoq. ' + again)
        b.sh('mcopy -D o -o -i %s /tmp/loader.conf ::/loader/loader.conf </dev/null; sync' % E)
        step('loader')
    with Spinner('Partitioning'), Critical():
        set_state('Arduino\'s Linux is gone from the board and unoq is not complete. ' + again)
        for i, (sec, _) in enumerate(table):
            b.sh('dd if=/tmp/gpt%d of=/dev/r%sc bs=512 seek=%d 2>/dev/null' % (i, DISK, sec))
            step('gpt%d' % i)
        # what may be left of an older label would be believed
        for first in [root0] + old:
            b.sh('dd if=/dev/zero of=/dev/r%sc bs=512 seek=%d count=16 2>/dev/null' % (DISK, first))
        step('zero')
        b.sh('disklabel -c %s >/dev/null' % DISK)
        lab = b.sh('disklabel %s 2>/dev/null' % DISK)
        i = lab.index('16 partitions:')
        lab = lab[lab.index('# /dev/'):i] + '''16 partitions:
#                size           offset  fstype [fsize bsize   cpg]
  a: %d %d 4.2BSD 2048 16384 1
  c: %d 0 unused
  i: %d %d MSDOS
''' % (rootn, root0, secs, espn, esp0)
        b.put_text(lab, '/tmp/label')
        b.sh('disklabel -R %s /tmp/label' % DISK)
        now, m = esp_of(b)
        if now != '/dev/%si' % DISK or int(m.group(3)) != esp0:
            raise Stop('The new disk label was not taken:\n' +
                       b.sh('disklabel %s' % DISK))
        step('label')
    with Spinner('Making the file systems'):
        b.sh('newfs -q -O 2 /dev/r%sa' % DISK, 300)
    step('newfs')
    with Spinner('Installing the system'):
        b.put_text('/dev/%sa / ffs rw 1 1\n' % DISK, '/tmp/fstab')
        # base.tgz leaves out what an update must not touch: the rest is here
        b.sh('''set -e; mount /dev/%sa /mnt; cd /mnt
tar -xzpf /tmp/base.tgz
mkdir -p dev home mnt root tmp var/run var/log var/db var/empty
chmod 700 root; chmod 1777 tmp
: >var/run/utmp; : >var/log/wtmp
cp -p /etc/master.passwd /etc/group /etc/shells etc/
cp /tmp/fstab etc/fstab; chmod 644 etc/fstab
cd /; umount /mnt; sync; rm /tmp/base.tgz''' % DISK, 900)
        # Arduino's boot entries start a Linux that is gone
        out = b.sh('mdir -b -i /dev/%si ::/loader/entries </dev/null' % DISK)
        for f in re.findall(r'^::/loader/entries/([\w.+~-]+\.conf(?:\S*)?)$', out, re.M | re.I):
            if f.lower() != 'unoq.conf':
                b.sh("mdel -i /dev/%si '::/loader/entries/%s' </dev/null" % (DISK, f))
        b.put_text(entry(BOOTOPTS + ' root=%sa' % DISK), '/tmp/unoq.conf')
        b.sh('mcopy -D o -o -i /dev/%si /tmp/unoq.conf ::/loader/entries/unoq.conf '
             '</dev/null; sync' % DISK)
    step('root')
    ok('System installed')
    with Spinner('Starting unoq from the disk'):
        b.reboot()
        up = b.wait(300)
    if not up or not on_disk(b):
        raise Stop('The board does not run from its disk. Reset it and start the '
                   'installer again: it goes on from here.')
    step('started')
    done_installing(b)
    set_state('unoq is installed on the board.')
    out, st = b.sh('unoq-verify', 300, check=False)
    if st != 0:
        raise Stop('The files on the board differ from the release:\n' + out)
    ok('%s runs from the disk' % bold(b.word('uname -v')))


def done_installing(b):
    """It runs from its disk, so the install is over.  A mark left behind would
    one day make the installer "go on", over the files of the user."""
    b.sh('mdel -i /dev/%si ::/EFI/unoq/installing </dev/null 2>/dev/null; sync' % DISK,
         check=False)
    if b.sh('mdir -b -i /dev/%si ::/EFI/unoq/installing </dev/null' % DISK, check=False)[1] == 0:
        raise Stop('Can\'t write the board\'s boot partition.')


# ---------- arduq ----------

def offer_arduq(opt, ref):
    link = os.path.expanduser('~/.local/bin/arduq')
    if opt.arduq is False or shutil.which('arduq') or os.path.lexists(link):
        return
    head('arduq')
    note('a command for this PC: a shell on the board, commands, copying files')
    if not opt.arduq and not ask('Install it into ~/.local/bin?'):
        return
    top = os.path.expanduser('~/.local/share/unoq')
    raw = os.environ.get('UNOQ_RAW', 'https://raw.githubusercontent.com/%s/%s' % (REPO, ref))
    # con.py builds hassh64 from its source when it copies over the console
    got = {}
    for f in ('tools/arduq', 'tools/con.py', 'userland/hassh64/hassh64.c',
              'userland/hassh64/hassh.h', 'userland/hassh64/LICENSE'):
        with fetch('%s/%s' % (raw, f)) as r:
            got[f] = r.read()
    for f, data in got.items():
        p = os.path.join(top, f)
        os.makedirs(os.path.dirname(p), exist_ok=True)
        with open(p, 'wb') as o:
            o.write(data)
    os.chmod(top + '/tools/arduq', 0o755)
    os.makedirs(os.path.dirname(link), exist_ok=True)
    os.symlink(top + '/tools/arduq', link)
    ok('arduq installed; "arduq -h" explains it')
    if os.path.dirname(link) not in os.environ.get('PATH', '').split(':'):
        warn('~/.local/bin is not in your PATH: add it, or run ~/.local/bin/arduq')


# ---------- main ----------

def options():
    p = argparse.ArgumentParser(add_help=False)
    p.add_argument('-h', '--help', action='store_true')
    p.add_argument('--check', action='store_true')
    p.add_argument('-y', '--yes', action='store_true')
    p.add_argument('--wipe', action='store_true')
    p.add_argument('--backup', default='~/unoq-backup')
    p.add_argument('--no-wait', dest='wait', action='store_false')
    p.add_argument('--force', action='store_true')
    p.add_argument('--keep', type=int, metavar='N')
    p.add_argument('--restore', metavar='DIR')
    p.add_argument('--arduq', action='store_true', default=None)
    p.add_argument('--no-arduq', dest='arduq', action='store_false')
    opt = p.parse_args()
    if opt.keep is not None and opt.keep < 1:
        p.error('--keep needs a number from 1 up')
    if opt.restore and opt.check:
        p.error('--check and --restore do not go together')
    return opt


def find_board():
    """('unoq', Board) or ('stock', Stock)"""
    with Spinner('Looking for an UNO Q'):
        if len(glob.glob('/dev/serial/by-id/usb-unoq_*-if00')) > 1 and not TEST:
            raise Stop('More than one UNO Q is plugged in. Leave only the one to install.')
        b = Board()
        if console_dev():
            if b.wait(20):
                return 'unoq', b
            raise Stop('The board\'s console does not answer. Is another program using it '
                       '(screen, a serial monitor)?')
        s = find_stock()
        if s:
            return 'stock', s
        ids = {(open(f).read().strip(), open(f[:-6] + 'Product').read().strip())
               for f in glob.glob('/sys/bus/usb/devices/*/idVendor')}
    if ('05c6', '9008') in ids:
        raise Stop('The board is in flash mode. Unplug it, take the jumper off and '
                   'plug it in again.')
    raise Stop('No UNO Q found. Plug it into this PC with a USB-C data cable and give it '
               'a minute to start.')


def run(opt, tmp):
    print('\n  %s  %s' % (bold('unoq'), dim('installer for the Arduino UNO Q')))
    head('Board')
    kind, board = find_board()
    got = None
    if kind == 'unoq':
        old = board.word('uname -v')
        if on_disk(board):
            ok('UNO Q running unoq %s' % bold(old))
            if not old.startswith('base-') and not opt.force:
                raise Stop('This is not the base system, which is the only one with releases. '
                           '--force replaces it.')
            if not opt.check:
                done_installing(board)
                unfinished(board, old)
        else:
            g = read_gpt(board)
            got = interrupted(board, g)
            if not got and not is_stock(g):
                raise Stop('unoq runs from memory although there is one on the disk. '
                           'Reset the board and start again.')
            ok('UNO Q running unoq from memory%s' %
               (', an install was interrupted' if got in ('boot', 'disk') else ''))
            kind = 'memory'
    else:
        ok('UNO Q with %s' % bold('Arduino\'s Linux'))

    if opt.restore:
        if kind != 'unoq':
            raise Stop('--restore needs a board that runs unoq from its disk. Install it '
                       'first, then restore.')
        restore(board, old, opt)
        return

    head('Release')
    tag = TEST.get('tag') or choose_release(opt.wait and not opt.check, opt.yes)
    # "base-1234567-20261230.141249" was built from "unoq-...-1234567"
    if kind == 'unoq' and old.split('-')[1:2] == [tag[-7:]] and 'dirty' not in old:
        if not opt.force:
            ok('The board is up to date')
            if not opt.check:
                offer_arduq(opt, tag)
            return
    if opt.check:
        note('The board can be %s' % ('updated' if kind == 'unoq' else 'installed'))
        return
    if kind == 'unoq':
        note('Your files and the boot partition are backed up first; your files, settings, '
             'accounts and packages stay as they are')
        if not opt.yes and not ask('Update %s to %s?' % (old.split('-')[1], tag[-7:])):
            raise Stop('Not updated.' if sys.stdin.isatty() else
                       'There is no terminal to ask on; --yes updates without asking.')
    elif got == 'disk':
        note('The backup was made before it was interrupted; this goes on with the disk')
        if not opt.wipe and not ask('Go on with the install?'):
            raise Stop('Not installed.' if sys.stdin.isatty() else
                       'There is no terminal to ask on; --wipe goes on without asking.')
    else:
        print()
        if got == 'done':
            warn(bold('The unoq on the disk is complete, but the board does not run from it. '
                      'This erases it with all your files.'))
            note('A reset may be all it needs')
        else:
            warn(bold('This erases Arduino\'s Linux and everything on the board.'))
            note('App Lab and your apps will not run on unoq.')
        note('The whole eMMC is copied to this '
             'PC first, which takes some minutes and up to 16 or 32 GB.')
        note('This path has been tested in an emulator only, not yet on a real board.')
        if not opt.wipe:
            if not sys.stdin.isatty():
                raise Stop('There is no terminal to ask on; --wipe goes on without asking.')
            if input('  %s Type "wipe" to go on: ' % paint('36', '?')).strip() != 'wipe':
                raise Stop('Nothing was changed.')
    rel = download(tag, tmp)
    if kind == 'unoq':
        update(board, rel, old, opt)
    else:
        if kind == 'stock':
            head('First start')
            board = boot_from_stock(board, rel, tmp)
        install(board, rel, opt, got)
    offer_arduq(opt, tag)
    head('Done')
    note('A shell on the board: arduq, or any serial terminal on its console')
    print()


def main():
    opt = options()
    if opt.help:
        print(__doc__.strip())
        return 0
    open_log()
    log('options: %s' % vars(opt))
    rc = 1
    try:
        with tempfile.TemporaryDirectory(prefix='unoq-', dir=TEST.get('tmp')) as tmp:
            run(opt, tmp)
        return 0
    except Stop as e:
        line(BAD, '31', str(e))
    except (urllib.error.URLError, socket.timeout) as e:
        line(BAD, '31', 'Can\'t reach GitHub: %s' % getattr(e, 'reason', e))
        note(state)
    except OSError as e:
        line(BAD, '31', 'Lost the board or the disk: %s' % e)
        note(state)
    except (KeyboardInterrupt, EOFError):
        line(BAD, '31', 'Stopped. ' + state)
        rc = 130
    if logfile:
        note('Log: %s' % logfile.name)
    return rc


if __name__ == '__main__':
    sys.exit(main())
