#!/usr/bin/env python3
"""pkgxlate - stage foreign packages for the unoq rootfs.

unoq's native package manager (`pkg`, see docs/pkg.md) installs OpenBSD's
arm64 packages on the board.  This host-side helper stages foreign packages
(.deb/.rpm/.pkg.tar.*) into a rootfs tree assembled by tools/build-userland.sh
and profiles/*/userland.sh (BIN/SBIN/UBIN program lists), shipped as
obj/<profile>/base.tgz / the ESP image.  It places their payload files under
a staging directory that mirrors the rootfs layout, writes a per-package
manifest under <out>/var/lib/pkgx/, and reports how the declared dependencies
fare against an installed reference and an optional local repo index.

It only parses archives - payload binaries are never executed.  Optional
tools used when present: bsdtar (all tar/cpio/zstd work), rpm/rpm2cpio
(rpm metadata + payload).  Everything else is Python stdlib.

  pkgxlate.py inspect PACKAGE [PACKAGE...]
  pkgxlate.py import  PACKAGE [PACKAGE...] --out DIR
                  [--installed-manifest FILE | --installed-dir DIR]
                  [--repo-index DIR] [--report PATH]
                  [--target-arch ARCH] [--force-arch] [--strict]

Formats: .deb (ar: debian-binary, control.tar.*, data.tar.*),
.rpm (lead+headers; rpm2cpio payload, best effort),
.pkg.tar.zst/.xz/.gz (Arch: .PKGINFO/.BUILDINFO + payload tar).

Installed reference: --installed-manifest takes a JSON file (our
var/lib/pkgx/*.json record, an index {"packages":[...]}, a {name: ver}
dict, or a list of {"name","version"}); --installed-dir scans
DIR/var/lib/pkgx/*.json.  --repo-index DIR is scanned recursively for
*.deb/*.rpm/*.pkg.tar.* and indexed by package name for provider hints.
"""
import argparse, json, os, re, shlex, shutil, subprocess, sys, tarfile
import tempfile
from dataclasses import dataclass, field
from pathlib import Path

TARGET_ARCH = 'aarch64'          # unoq ships aarch64 only
META_FILES = {'.PKGINFO', '.BUILDINFO', '.MTREE'}   # arch pkg tar roots
HAVE_BSDTAR = shutil.which('bsdtar') is not None
HAVE_RPM2CPIO = shutil.which('rpm2cpio') is not None
HAVE_RPM = shutil.which('rpm') is not None


# ---------------------------------------------------------------- deps ----

@dataclass
class Dep:
    name: str
    op: str = ''                  # deb: >> << >= <= = != ; rpm/pkg: >= > = etc.
    ver: str = ''

    def __str__(self):
        return f'{self.name}{(" " + self.op + " " + self.ver) if self.ver else ""}'


@dataclass
class DepGroup:
    alts: list = field(default_factory=list)   # | separated alternatives
    field: str = ''                            # Depends / Pre-Depends / ...

    def __str__(self):
        return ' | '.join(str(a) for a in self.alts)


def _strip_restrictions(s):
    # remove [arch ...] and <profile ...> restrictions (may nest nothing)
    prev = None
    while prev != s:
        prev = s
        s = re.sub(r'\[[^\]]*\]', '', s)
        s = re.sub(r'<[^>]*>', '', s)
    return s.strip()


def parse_dep_alternative(alt):
    """One '|'-free dependency spec -> Dep.  Handles deb '(rel ver)',
    rpm 'name >= ver' / 'name(ver)', arch 'name>=ver' styles."""
    alt = _strip_restrictions(alt.strip())
    if not alt:
        return None
    alt = re.sub(r':(any|native|host)$', '', alt)   # deb arch qualifier
    # deb style: name (op ver)
    m = re.match(r'^(?P<name>\S+)\s*\((?P<rel>[^)]*)\)\s*$', alt)
    if m:
        name = re.sub(r':(any|native|host)$', '', m.group('name'))
        rel = m.group('rel').strip()
        parts = rel.split(None, 1)
        op = parts[0] if parts and parts[0] in ('>>', '<<', '>=', '<=', '=', '!=', '>', '<') else '='
        ver = parts[1] if len(parts) > 1 and parts[0] in ('>>', '<<', '>=', '<=', '=', '!=', '>', '<') else rel
        if len(parts) == 1:
            ver = parts[0]
        return Dep(name, op if ver else '', ver)
    # rpm style: name(op) ver  e.g. libc.so.6()(64bit) >= 2.34  -- keep raw name
    m = re.match(r'^(?P<name>\S+)\s*(?P<op>>=|<=|=|!=|>>|<<|>|<)?\s*(?P<ver>\S+)?$', alt)
    if m:
        name = m.group('name')
        # rpm provides-style names like foo(x86-64) / libc.so.6()(64bit):
        # drop all (...) capability/arch decorations
        name = re.sub(r'\([^)]*\)', '', name)
        return Dep(name, m.group('op') or '', m.group('ver') or '')
    return Dep(alt)


def parse_deb_relationships(field_value):
    """'a (>= 1) | b, c' -> [DepGroup, ...]"""
    groups = []
    for entry in field_value.split(','):
        entry = entry.strip()
        if not entry:
            continue
        alts = [d for d in (parse_dep_alternative(a) for a in entry.split('|')) if d]
        if alts:
            groups.append(DepGroup(alts))
    return groups


def parse_pkginfo_depends(text):
    """depends=( 'a>=1' 'b' ) possibly multiline -> DepGroups."""
    groups = []
    for m in re.finditer(r"(?m)^\s*(depends?|optdepends?)\s*=\s*\((.*?)\)", text, re.S):
        kind = m.group(1)
        for tok in re.findall(r"'([^']*)'|\"([^\"]*)\"|(\S+)", m.group(2)):
            spec = next(t for t in tok if t).strip()
            if not spec:
                continue
            # optdepend 'bash: for scripts' -> keep just the name part
            spec = re.split(r':\s', spec, maxsplit=1)[0]
            # arch 'name>=ver' / 'name=ver' / plain; name is greedy up to
            # the first version operator so 'libfoo>=1.0' parses right
            mm = re.match(r'^(?P<name>[^\s<>=!]+)\s*(?P<op>>=|<=|=|!=|>>|<<|>|<)?\s*(?P<ver>\S+)?$', spec)
            if mm:
                d = Dep(mm.group('name').strip(), mm.group('op') or '', mm.group('ver') or '')
            else:
                d = Dep(spec)
            if kind.startswith('opt'):
                groups.append(DepGroup([d], field='optdepends'))
            else:
                groups.append(DepGroup([d], field='depends'))
    return groups


# ------------------------------------------------------- version compare --

def _verruns(s):
    """split a version piece into (is_digit, text) runs"""
    out, i = [], 0
    while i < len(s):
        j = i
        while j < len(s) and s[j].isdigit() == s[i].isdigit():
            j += 1
        out.append((s[i].isdigit(), s[i:j]))
        i = j
    return out


def vercmp(a, b):
    """Compare two deb/rpm-ish versions: [epoch:]upstream[-revision]."""
    ea, _, ra = a.partition(':') if ':' in a else ('0', '', a)
    eb, _, rb = b.partition(':') if ':' in b else ('0', '', b)
    try:
        ea_i, eb_i = int(ea or 0), int(eb or 0)
    except ValueError:
        ea_i = eb_i = 0
    if ea_i != eb_i:
        return -1 if ea_i < eb_i else 1
    sep_a = '-' in ra
    sep_b = '-' in rb
    ua, _, da = ra.rpartition('-')
    ub, _, db = rb.rpartition('-')
    if not sep_a:
        ua, da = ra, ''
    if not sep_b:
        ub, db = rb, ''
    c = _cmp_part_key(ua, ub)
    if c:
        return c
    return _cmp_part_key(da, db)


def _cmp_part_key(a, b):
    ra, rb = _verruns(a), _verruns(b)
    for (da, ta), (db, tb) in zip(ra, rb):
        if da and db:
            na, nb = int(ta), int(tb)
            if na != nb:
                return -1 if na < nb else 1
        elif da != db:
            return -1 if da else 1
        else:
            ca, cb = ta.replace('~', '\x00'), tb.replace('~', '\x00')
            if ca != cb:
                return -1 if ca < cb else 1
    if len(ra) != len(rb):
        longer = ra if len(ra) > len(rb) else rb
        nxt = longer[min(len(ra), len(rb))][1]
        # '~' sorts before everything, even end-of-string: a version whose
        # next run starts with '~' is *older* than the shorter one
        if nxt.startswith('~'):
            return -1 if len(ra) > len(rb) else 1
        return -1 if len(ra) < len(rb) else 1
    return 0


def version_satisfies(installed_ver, op, want_ver):
    if not want_ver:
        return True
    try:
        c = vercmp(installed_ver, want_ver)
    except Exception:
        return True                      # unparseable: don't block
    return {'=': c == 0, '!=': c != 0, '>': c > 0, '>=': c >= 0,
            '<': c < 0, '<=': c <= 0,
            '>>': c > 0, '<<': c < 0}.get(op or '=', c == 0)


# ------------------------------------------------------------ arch map ----

ARCH_MAP = {
    'amd64': 'x86_64', 'x86_64': 'x86_64', 'x64': 'x86_64',
    'i386': 'x86', 'i486': 'x86', 'i586': 'x86', 'i686': 'x86', 'x86': 'x86',
    'arm64': 'aarch64', 'aarch64': 'aarch64',
    'arm': 'arm', 'armv6': 'arm', 'armv7': 'arm', 'armhf': 'arm',
    'all': 'any', 'noarch': 'any', 'any': 'any', 'source': 'src',
    'src': 'src', 'nosrc': 'src',
}


def norm_arch(a):
    a = (a or '').strip().lower()
    return ARCH_MAP.get(a, a)


def arch_status(arch, target):
    na = norm_arch(arch)
    if na in ('any', ''):
        return 'any'
    if na == norm_arch(target):
        return 'ok'
    return 'mismatch'


# ------------------------------------------------------------- package ----

@dataclass
class Pkg:
    path: str
    fmt: str                       # deb | rpm | pkg
    name: str = ''
    version: str = ''
    arch: str = ''
    dep_groups: list = field(default_factory=list)   # DepGroup
    provides: list = field(default_factory=list)     # raw strings
    files: list = field(default_factory=list)        # payload relpaths
    meta: dict = field(default_factory=dict)         # raw control fields
    warnings: list = field(default_factory=list)
    tmp_payload: str = ''          # extracted payload dir (kept until import)

    def record(self):
        return {'name': self.name, 'version': self.version, 'arch': self.arch,
                'format': self.fmt, 'source': self.path,
                'depends': [str(g) for g in self.dep_groups],
                'provides': self.provides, 'files': self.files}


# --------------------------------------------------------- archive i/o -----

def _run(cmd, **kw):
    return subprocess.run(cmd, capture_output=True, text=True, **kw)


def ar_members(data):
    """Parse a System V ar archive -> {name: bytes}."""
    if not data.startswith(b'!<arch>\n'):
        raise ValueError('not an ar archive')
    off, members, strtab = 8, {}, b''
    while off + 60 <= len(data):
        hdr = data[off:off + 60]
        try:
            size = int(hdr[48:58].decode().strip())
        except ValueError:
            break
        name = hdr[0:16].decode('ascii', 'replace').strip()
        body = data[off + 60:off + 60 + size]
        off += 60 + size + (size & 1)
        if name == '//':
            strtab = body
            continue
        if name in ('/', '/SYM64/'):
            continue
        if name.startswith('/') and name[1:].isdigit() and strtab:
            i = int(name[1:])
            end = strtab.find(b'/\n', i)
            name = strtab[i:end if end >= 0 else None].decode().rstrip('/')
        else:
            name = name.rstrip('/')
        members[name] = body
    return members


def _untar_names(arc, cwd=None):
    """member names of a (possibly compressed) tar-ish file; [] on failure."""
    try:
        with tarfile.open(arc, 'r:*') as t:
            return [m.name for m in t.getmembers()]
    except Exception:
        pass
    if HAVE_BSDTAR:
        r = _run(['bsdtar', '-tf', str(arc)])
        if r.returncode == 0:
            return [l for l in r.stdout.splitlines() if l.strip()]
    return []


def _untar_extract(arc, dest):
    """extract tar-ish archive into dest; prefer bsdtar (handles zst/lz4/cpio)."""
    if HAVE_BSDTAR:
        r = _run(['bsdtar', '-xf', str(arc), '-C', str(dest)])
        if r.returncode == 0 or os.listdir(dest):
            return r.stderr.strip()
    # fallback: python tarfile (gz/bz2/xz; zst via 'r:zst' on py>=3.14)
    for mode in ('r:*', 'r:zst', 'r|*'):
        try:
            with tarfile.open(arc, mode) as t:
                t.extractall(dest, filter='data')
            return ''
        except Exception:
            continue
    raise RuntimeError(f'cannot extract {arc}')


def _write_tmp(data, suffix):
    f = tempfile.NamedTemporaryFile(suffix=suffix, delete=False)
    f.write(data)
    f.close()
    return f.name


# ---------------------------------------------------------------- .deb ---

def load_deb(path):
    data = Path(path).read_bytes()
    members = ar_members(data)
    ctl_name = next((n for n in members if n.startswith('control.tar')), None)
    dat_name = next((n for n in members if n.startswith('data.tar')), None)
    if not ctl_name or not dat_name:
        raise ValueError('deb missing control.tar/data.tar members')

    ctl_arc = _write_tmp(members[ctl_name], Path(ctl_name).suffix or '.tar')
    dat_arc = _write_tmp(members[dat_name], Path(dat_name).suffix or '.tar')
    try:
        cdir = tempfile.mkdtemp(prefix='pkgx-ctl-')
        _untar_extract(ctl_arc, cdir)
        control = {}
        for p in Path(cdir).rglob('control'):
            if p.is_file():
                control = _parse_rfc822(p.read_text(errors='replace'))
                break

        pkg = Pkg(path=path, fmt='deb',
                  name=control.get('Package', ''),
                  version=control.get('Version', ''),
                  arch=control.get('Architecture', ''))
        pkg.meta = {k: v for k, v in control.items() if k in (
            'Package', 'Version', 'Architecture', 'Depends', 'Pre-Depends',
            'Recommends', 'Suggests', 'Enhances', 'Breaks', 'Conflicts',
            'Provides', 'Description')}
        for field_name in ('Pre-Depends', 'Depends', 'Recommends',
                           'Suggests', 'Enhances'):
            if control.get(field_name):
                for g in parse_deb_relationships(control[field_name]):
                    g.field = field_name
                    pkg.dep_groups.append(g)
        if control.get('Provides'):
            pkg.provides = [s.strip() for s in control['Provides'].split(',')]
        # payload: names + extracted dir
        names = _untar_names(dat_arc)
        pkg.files = sorted(_norm_member(n) for n in names
                           if _norm_member(n) and not n.endswith('/'))
        pkg.tmp_payload = tempfile.mkdtemp(prefix='pkgx-data-')
        w = _untar_extract(dat_arc, pkg.tmp_payload)
        if w:
            pkg.warnings.append(f'data.tar: {w}')
        return pkg
    finally:
        for a in (ctl_arc, dat_arc):
            try:
                os.unlink(a)
            except OSError:
                pass


def _parse_rfc822(text):
    fields, key = {}, None
    for line in text.splitlines():
        if line.startswith((' ', '\t')) and key:
            fields[key] += ' ' + line.strip()
        elif ':' in line:
            key, _, val = line.partition(':')
            key, val = key.strip(), val.strip()
            if key in fields:
                fields[key] += ' ' + val
            else:
                fields[key] = val
    return fields


# ---------------------------------------------------------------- .rpm ---

def load_rpm(path):
    pkg = Pkg(path=path, fmt='rpm')
    # filename fallback for name/version
    base = Path(path).name
    stem = re.sub(r'\.(rpm|src\.rpm)$', '', base)
    parts = stem.rsplit('-', 2)
    if len(parts) == 3:
        pkg.name, pkg.version = parts[0], f'{parts[1]}-{parts[2]}'

    if HAVE_RPM:
        q = _run(['rpm', '-qp', '--qf',
                  '%{NAME}|%{EPOCHNUM}:%{VERSION}-%{RELEASE}|%{ARCH}\n', path])
        if q.returncode == 0 and '|' in q.stdout:
            n, vr, a = q.stdout.strip().split('|', 2)
            pkg.name, pkg.arch = n, a
            epoch, _, rest = vr.partition(':')
            pkg.version = (f'{epoch}:' if epoch not in ('(none)', '0', '') else '') + rest
        for tag, fname in (('--requires', 'requires'), ('--provides', 'provides')):
            r = _run(['rpm', '-qp', tag, path])
            if r.returncode == 0:
                vals = [l.strip() for l in r.stdout.splitlines() if l.strip()]
                if fname == 'requires':
                    vals = [v for v in vals if not v.startswith('rpmlib(')]
                    for v in vals:
                        d = parse_dep_alternative(v)
                        if d:
                            pkg.dep_groups.append(DepGroup([d], field='requires'))
                else:
                    pkg.provides = vals
    else:
        pkg.warnings.append('rpm(1) not found; metadata incomplete')

    if HAVE_RPM2CPIO and HAVE_BSDTAR:
        cpio = tempfile.NamedTemporaryFile(suffix='.cpio', delete=False)
        cpio.close()
        # binary payload: redirect straight to the file, never through text mode
        rr = _run(f'rpm2cpio {shlex.quote(path)} > {shlex.quote(cpio.name)}',
                  shell=True)
        if rr.returncode != 0 or os.path.getsize(cpio.name) == 0:
            pkg.warnings.append('rpm2cpio failed; no payload extracted')
            try:
                os.unlink(cpio.name)
            except OSError:
                pass
            return pkg
        pkg.tmp_payload = tempfile.mkdtemp(prefix='pkgx-rpm-')
        _run(['bsdtar', '-xf', cpio.name, '-C', pkg.tmp_payload])
        names = _run(['bsdtar', '-tf', cpio.name]).stdout.splitlines()
        pkg.files = sorted(_norm_member(n) for n in names if _norm_member(n))
        try:
            os.unlink(cpio.name)
        except OSError:
            pass
    elif not HAVE_RPM2CPIO:
        pkg.warnings.append('rpm2cpio not found; no payload extracted')
    elif not HAVE_BSDTAR:
        pkg.warnings.append('bsdtar not found; rpm payload not extracted')
    return pkg


# ------------------------------------------------------------- .pkg.tar --

def load_pkg(path):
    """Arch .pkg.tar.zst/.xz/.gz: .PKGINFO + payload."""
    tmp = tempfile.mkdtemp(prefix='pkgx-pkg-')
    err = _untar_extract(path, tmp)
    pkginfo = Path(tmp) / '.PKGINFO'
    if not pkginfo.is_file():
        raise ValueError(f'{path}: no .PKGINFO - not an Arch package tar')
    kv = {}
    for line in pkginfo.read_text(errors='replace').splitlines():
        if '=' in line:
            k, _, v = line.partition('=')
            kv[k.strip()] = v.strip()
    pkg = Pkg(path=path, fmt='pkg',
              name=kv.get('pkgname', ''),
              version='-'.join(x for x in (kv.get('pkgver', ''),
                                            kv.get('pkgrel', '')) if x),
              arch=kv.get('arch', ''))
    raw = pkginfo.read_text(errors='replace')
    pkg.dep_groups = parse_pkginfo_depends(raw)
    opt = re.search(r'(?m)^optdepends?\s*=\s*\((.*?)\)', raw, re.S)
    if opt:
        pkg.meta['optdepends'] = opt.group(1).strip()
    # file list: everything except root-level meta files
    names = []
    for p in Path(tmp).rglob('*'):
        rel = p.relative_to(tmp).as_posix()
        if '/' not in rel and rel in META_FILES:
            continue
        names.append(rel + ('/' if p.is_dir() else ''))
    pkg.files = sorted(_norm_member(n) for n in names if _norm_member(n))
    pkg.tmp_payload = tmp
    if err:
        pkg.warnings.append(f'extract: {err}')
    return pkg


# ------------------------------------------------------------- dispatch --

def _norm_member(n):
    n = n.strip()
    while n.startswith('./'):
        n = n[2:]
    n = n.lstrip('/')
    return n.rstrip('/') if n != '' else ''


def sniff(path):
    "-> format guess from magic/extension"""
    p = Path(path)
    try:
        head = p.open('rb').read(8)
    except OSError as e:
        raise ValueError(str(e))
    if head.startswith(b'!<arch>'):
        return 'deb'
    if head.startswith(b'\xed\xab\xee\xdb'):
        return 'rpm'
    # anything else tar-family: an Arch package carries a .PKGINFO member
    names = _untar_names(path)
    if any(_norm_member(n) == '.PKGINFO' for n in names):
        return 'pkg'
    if names:
        raise ValueError(f'{path}: tar archive without .PKGINFO (not a package)')
    raise ValueError(f'{path}: unrecognized package format')


def load_package(path):
    fmt = sniff(path)
    if fmt == 'deb':
        return load_deb(path)
    if fmt == 'rpm':
        return load_rpm(path)
    if fmt == 'pkg':
        return load_pkg(path)
    raise ValueError(f'{path}: unsupported format {fmt}')


# ------------------------------------------------------- installed refs ---

def records_from_obj(obj):
    """normalize a JSON object into [{'name','version',...}] records"""
    recs = []
    if isinstance(obj, dict):
        if isinstance(obj.get('packages'), list):
            return records_from_obj(obj['packages'])
        if 'name' in obj:
            return [obj]
        # {name: version} map
        return [{'name': k, 'version': str(v)} for k, v in obj.items()]
    if isinstance(obj, list):
        for it in obj:
            if isinstance(it, str):
                n, _, v = it.partition(' ')
                recs.append({'name': n, 'version': v})
            elif isinstance(it, dict) and 'name' in it:
                recs.append(it)
    return recs


def load_installed_manifest(path):
    obj = json.loads(Path(path).read_text())
    return records_from_obj(obj)


def load_installed_dir(path):
    d = Path(path)
    recs = []
    pkgdir = d / 'var' / 'lib' / 'pkgx'
    candidates = sorted(pkgdir.glob('*.json')) if pkgdir.is_dir() else []
    candidates += sorted(d.rglob('*.pkgx.json')) if d.is_dir() else []
    for f in candidates:
        try:
            recs += records_from_obj(json.loads(f.read_text()))
        except Exception:
            pass
    return recs


def build_repo_index(path):
    """scan dir for packages; return {name: [{'path','version'}]}"""
    idx = {}
    exts = ('.deb', '.rpm')
    for p in sorted(Path(path).rglob('*')):
        if not p.is_file():
            continue
        n = p.name
        if not (n.endswith(exts) or '.pkg.tar.' in n):
            continue
        try:
            pkg = load_package(p)
        except Exception:
            continue
        if pkg.name:
            idx.setdefault(pkg.name, []).append(
                {'path': str(p), 'version': pkg.version})
    return idx


# ---------------------------------------------------------- dep check -----

WEAK_FIELDS = {'Recommends', 'Suggests', 'Enhances', 'optdepends', 'recommends', 'suggests'}


def check_deps(pkgs, installed_recs, repo_idx):
    """installed_recs: records already present + batch (batch flagged)."""
    inst = {}
    prov = {}                     # virtual provide name -> [versions]
    for r in installed_recs:
        inst.setdefault(r.get('name', ''), []).append(r.get('version', ''))
        for pv in r.get('provides', []):
            d = parse_dep_alternative(str(pv))
            if d:
                prov.setdefault(d.name, []).append(d.ver or r.get('version', ''))

    report = {'packages': [], 'missing': [], 'missing_weak': [],
              'satisfied': 0, 'total': 0, 'total_weak': 0}
    for pkg in pkgs:
        entry = {'name': pkg.name, 'version': pkg.version,
                 'deps': [], 'warnings': list(pkg.warnings)}
        for g in pkg.dep_groups:
            weak = g.field in WEAK_FIELDS
            report['total'] += 0 if weak else 1
            report['total_weak'] += 1 if weak else 0
            ok = None
            for alt in g.alts:
                vers = inst.get(alt.name) or prov.get(alt.name)
                if vers is None:
                    continue
                if any(version_satisfies(v, alt.op, alt.ver) for v in vers):
                    ok = alt
                    break
            if ok is not None:
                report['satisfied'] += 0 if weak else 1
                entry['deps'].append({'spec': str(g), 'status': 'ok',
                                      'field': g.field, 'weak': weak,
                                      'matched': str(ok)})
            else:
                providers = []
                if repo_idx:
                    for alt in g.alts:
                        providers += repo_idx.get(alt.name, [])
                item = {'package': pkg.name, 'spec': str(g),
                        'field': g.field, 'weak': weak, 'providers': providers}
                (report['missing_weak'] if weak else report['missing']).append(item)
                entry['deps'].append({'spec': str(g), 'status': 'MISSING',
                                      'field': g.field, 'weak': weak,
                                      'providers': providers})
        report['packages'].append(entry)
    return report


# ------------------------------------------------------------ staging ----

def _copy_payload(pkg, out):
    """copy extracted payload tree into staging root; returns file count."""
    src = Path(pkg.tmp_payload)
    count = 0
    for p in src.rglob('*'):
        rel = p.relative_to(src)
        # arch pkg meta files live at tar root
        if len(rel.parts) == 1 and rel.name in META_FILES:
            continue
        dest = out / rel
        if p.is_symlink():
            dest.parent.mkdir(parents=True, exist_ok=True)
            if dest.exists() or dest.is_symlink():
                dest.unlink()
            os.symlink(os.readlink(p), dest)
        elif p.is_dir():
            dest.mkdir(parents=True, exist_ok=True)
        elif p.is_file():
            dest.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(p, dest)
            count += 1
        # device nodes/fifos: bsdtar can't make them unprivileged; skipped
    return count


def _write_manifest(pkg, out):
    mdir = out / 'var' / 'lib' / 'pkgx'
    mdir.mkdir(parents=True, exist_ok=True)
    safe = re.sub(r'[^A-Za-z0-9._+-]', '_', pkg.name or 'unknown')
    rec = pkg.record()
    rec['files'] = pkg.files
    (mdir / f'{safe}.json').write_text(json.dumps(rec, indent=1) + '\n')
    return rec


def _rebuild_index(out):
    mdir = out / 'var' / 'lib' / 'pkgx'
    pkgs = []
    for f in sorted(mdir.glob('*.json')):
        try:
            pkgs.append(json.loads(f.read_text()))
        except Exception:
            pass
    (mdir / 'index.json').write_text(
        json.dumps({'packages': pkgs}, indent=1) + '\n')


def render_report_txt(pkgs, report, outdir):
    lines = ['pkgxlate dependency report', '=' * 60, '']
    for pkg, ent in zip(pkgs, report['packages']):
        lines.append(f"{pkg.name} {pkg.version}  [{pkg.fmt} {pkg.arch or '?'}]  {pkg.path}")
        for w in pkg.warnings:
            lines.append(f'  warning: {w}')
        for d in ent['deps']:
            mark = 'ok     ' if d['status'] == 'ok' else \
                   ('weak!  ' if d.get('weak') else 'MISSING')
            extra = ''
            if d['status'] == 'ok':
                extra = f'  (matched {d["matched"]})'
            elif d.get('providers'):
                extra = '  providers: ' + ', '.join(
                    f"{p['path']} ({p['version']})" for p in d['providers'])
            lines.append(f'  {mark} {d["spec"]} [{d.get("field","") or "dep"}]{extra}')
        lines.append('')
    lines.append(f"hard deps: {report['satisfied']}/{report['total']} satisfied, "
                 f"{len(report['missing'])} missing")
    if report['missing_weak']:
        lines.append(f"weak deps (recommends/suggests): {len(report['missing_weak'])} missing")
    return '\n'.join(lines) + '\n'


# ----------------------------------------------------------------- cli ----

def cmd_inspect(args):
    rc = 0
    for path in args.packages:
        try:
            pkg = load_package(path)
        except Exception as e:
            print(f'{path}: ERROR {e}', file=sys.stderr)
            rc = 1
            continue
        print(f'{pkg.name or "?"} {pkg.version or "?"}  arch={pkg.arch or "?"} '
              f'fmt={pkg.fmt} file={pkg.path}')
        for k in ('Package', 'Version', 'Architecture', 'Depends',
                  'Pre-Depends', 'Recommends', 'Suggests', 'Enhances'):
            if pkg.meta.get(k):
                print(f'  {k}: {pkg.meta[k]}')
        if pkg.provides:
            print(f'  Provides: {", ".join(pkg.provides)}')
        if pkg.dep_groups:
            print('  dependencies:')
            for g in pkg.dep_groups:
                print(f'    [{g.field or "dep"}] {g}')
        print(f'  payload files: {len(pkg.files)}')
        for w in pkg.warnings:
            print(f'  warning: {w}')
        if pkg.tmp_payload:
            shutil.rmtree(pkg.tmp_payload, ignore_errors=True)
    return rc


def cmd_import(args):
    pkgs = []
    for path in args.packages:
        try:
            pkgs.append(load_package(path))
        except Exception as e:
            print(f'{path}: ERROR {e}', file=sys.stderr)
            return 2

    target = norm_arch(args.target_arch)
    bad = [p for p in pkgs if arch_status(p.arch, target) == 'mismatch']
    for p in pkgs:
        st = arch_status(p.arch, target)
        if st == 'mismatch' and not args.force_arch:
            print(f'{p.path}: arch {p.arch} != target {target} '
                  f'(use --force-arch to stage anyway)', file=sys.stderr)
            return 2
        if st == 'mismatch':
            print(f'warning: {p.path}: arch {p.arch} != target {target}',
                  file=sys.stderr)
        for w in p.warnings:
            print(f'warning: {p.path}: {w}', file=sys.stderr)
    if bad and not args.force_arch:
        return 2

    out = Path(args.out)
    out.mkdir(parents=True, exist_ok=True)

    # installed reference = dir/manifest + everything in this batch
    installed = []
    if args.installed_manifest:
        installed += load_installed_manifest(args.installed_manifest)
    if args.installed_dir:
        installed += load_installed_dir(args.installed_dir)
    installed += [p.record() for p in pkgs]      # batch satisfies itself

    repo_idx = build_repo_index(args.repo_index) if args.repo_index else None
    report = check_deps(pkgs, installed, repo_idx)

    staged = 0
    for pkg in pkgs:
        staged += _copy_payload(pkg, out)
        _write_manifest(pkg, out)
        if pkg.tmp_payload:
            shutil.rmtree(pkg.tmp_payload, ignore_errors=True)
    _rebuild_index(out)

    rbase = Path(args.report) if args.report else out / 'pkgx-report'
    rbase.parent.mkdir(parents=True, exist_ok=True)
    Path(str(rbase) + '.txt').write_text(render_report_txt(pkgs, report, out))
    Path(str(rbase) + '.json').write_text(json.dumps(report, indent=1) + '\n')

    print(render_report_txt(pkgs, report, out).rstrip())
    print(f'\nstaged {staged} files under {out}; manifests in {out}/var/lib/pkgx/')
    print(f'reports: {rbase}.txt {rbase}.json')
    if report['missing'] and args.strict:
        return 1
    return 0


def main(argv=None):
    ap = argparse.ArgumentParser(
        prog='pkgxlate', description=__doc__.splitlines()[0])
    sub = ap.add_subparsers(dest='cmd', required=True)

    pi = sub.add_parser('inspect', help='dump metadata + deps, no extraction')
    pi.add_argument('packages', nargs='+')
    pi.set_defaults(fn=cmd_inspect)

    pm = sub.add_parser('import', help='stage packages into a rootfs tree')
    pm.add_argument('packages', nargs='+')
    pm.add_argument('--out', required=True, help='staging root (mirrors /)')
    pm.add_argument('--installed-manifest',
                    help='JSON manifest of installed packages')
    pm.add_argument('--installed-dir',
                    help='rootfs dir to scan (var/lib/pkgx/*.json)')
    pm.add_argument('--repo-index',
                    help='dir of .deb/.rpm/.pkg.tar.* to index for providers')
    pm.add_argument('--report', help='report path base (default <out>/pkgx-report)')
    pm.add_argument('--target-arch', default=TARGET_ARCH)
    pm.add_argument('--force-arch', action='store_true',
                    help='stage wrong-arch payloads anyway')
    pm.add_argument('--strict', action='store_true',
                    help='exit 1 when dependencies are missing')
    pm.set_defaults(fn=cmd_import)

    args = ap.parse_args(argv)
    return args.fn(args)


if __name__ == '__main__':
    sys.exit(main())
