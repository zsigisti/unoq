#!/usr/bin/env python3
"""Cross-build OpenBSD userland pieces for this kernel.

OpenBSD's Makefiles are evaluated by bmake with a shim mk directory
(tools/bsdmk) that only reports variables (SRCS, .PATH, CFLAGS, LDADD,
...).  This script then compiles with clang for aarch64-unknown-openbsd
against obj/sysroot and archives (lib) or statically links (prog).

  bsdbuild.py lib   <openbsd-dir> [--name X]
  bsdbuild.py shlib <openbsd-dir> [--name X]   PIC objects, libX.so.M.N
  bsdbuild.py prog  <openbsd-dir> [--out PATH]
"""
import argparse, concurrent.futures as cf, os, re, shlex, subprocess, sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SRC = ROOT / 'obj' / 'mirror'
OBJ = ROOT / 'obj'
SYSROOT = OBJ / 'sysroot'
MK = ROOT / 'tools' / 'bsdmk'
LIBDIR = SYSROOT / 'usr' / 'lib'
JOBS = os.cpu_count() or 4

RESDIR = subprocess.run(['clang', '-print-resource-dir'], capture_output=True,
                        text=True).stdout.strip()
BASE = ['clang', '--target=aarch64-unknown-openbsd', '-nostdinc',
        '-isystem', str(SYSROOT / 'usr/include'),
        '-idirafter', RESDIR + '/include',
        '-fno-pic', '-fno-pie', '-mno-outline-atomics', '-mbranch-protection=none',
        '-mcpu=cortex-a53', '-munaligned-access',
        '-fstack-protector-strong', '-fno-common', '-D__OpenBSD__',
        '-Wno-error', '-Wno-unused-command-line-argument']


def dumpvars(d, extra=()):
    r = subprocess.run(['bmake', '-m', str(MK), '-C', str(d),
                        'MACHINE=arm64', 'MACHINE_ARCH=aarch64',
                        'MACHINE_CPU=aarch64', *extra,
                        'dumpvars'], capture_output=True, text=True)
    if r.returncode:
        sys.exit(f'bmake failed in {d}:\n{r.stderr}')
    v = {}
    for line in r.stdout.splitlines():
        k, _, val = line.partition('=')
        # the :Q output is one level of shell quoting: split like a shell
        try:
            toks = shlex.split(val)
        except ValueError:
            toks = val.split()
        v[k] = [t for t in toks if t != '']
    return v


def find(name, paths, d):
    for p in [d, *paths]:
        f = Path(p) / name
        if f.exists():
            return f
    return None


def run(cmd, cwd=None):
    r = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True)
    if r.returncode:
        return ' '.join(map(shlex.quote, cmd)) + '\n' + r.stderr
    return None


def cflags_of(v):
    fl = v.get('CFLAGS', []) + v.get('CPPFLAGS', []) + v.get('COPTS', [])
    # drop host-specific bits from OpenBSD's defaults
    drop = {'-pipe', '-Werror'}
    return [f for f in fl if f not in drop]


PIC = False	# shlib: position-independent objects


def base_flags():
    if not PIC:
        return BASE
    return [f for f in BASE if f not in ('-fno-pic', '-fno-pie')] + \
        ['-fPIC', '-DPIC']


def compile_one(src, out, fl):
    out.parent.mkdir(parents=True, exist_ok=True)
    BASE = base_flags()
    if src.suffix in ('.S', '.s'):
        afl = [f for f in fl if f.startswith(('-I', '-D'))]
        cmd = BASE + afl + ['-c', str(src), '-o', str(out)]
    elif src.suffix in ('.cc', '.cpp', '.cxx'):
        cmd = [BASE[0] + '++'] + BASE[1:] + fl + ['-c', str(src), '-o',
                                                   str(out)]
    else:
        cmd = BASE + ['-std=gnu99'] + fl + ['-c', str(src), '-o', str(out)]
    return run(cmd, cwd=src.parent)


def gen_syscalls(v, outdir, fl, ainc):
    """libc/sys/Makefile.inc stub generation."""
    jobs = []
    kinds = [('ASM', 'RSYSCALL({n})'),
             ('ASM_NOERR', 'PSEUDO_NOERROR({n},{n})'),
             ('PSEUDO', 'PSEUDO({n},{s})'),
             ('PSEUDO_NOERR', 'PSEUDO_NOERROR({n},{s})'),
             ('HIDDEN', 'RSYSCALL_HIDDEN({s})')]
    for var, tmpl in kinds:
        for o in v.get(var, []):
            n = o[:-2]
            s = n[1:] if n.startswith('_') else n
            body = f'\t.file "{n}.S"\n#include "SYS.h"\n' + \
                tmpl.format(n=n, s=s) + '\n'
            f = outdir / 'gen' / f'{n}.S'
            f.parent.mkdir(parents=True, exist_ok=True)
            f.write_text(body)
            jobs.append((f, outdir / f'{n}.o', fl + ainc))
    return jobs


def gen_hash_helpers(v, outdir, paths, d):
    """libc/hash: md5hl.c etc. from helper.c."""
    srcs = []
    helper = find('helper.c', paths, d)
    if not helper:
        return srcs
    for f in v.get('CLEANFILES', []):
        m = re.match(r'(\w+?)hl\.c$', f)
        if not m:
            continue
        h = m.group(1)
        txt = helper.read_text()
        up = h.upper().replace('SHA512_256', 'SHA512_256')
        hdr = {'md5': 'md5.h', 'rmd160': 'rmd160.h', 'sha1': 'sha1.h'}.get(
            h, 'sha2.h')
        txt = txt.replace('hashinc', hdr).replace('HASH', up)
        if h == 'sha512_256':
            txt = txt.replace('SHA512_256_CTX', 'SHA2_CTX')
        elif h.startswith('sha2') or h.startswith('sha3') or \
                h.startswith('sha5'):
            txt = txt.replace(f'{up}_CTX', 'SHA2_CTX')
        out = outdir / 'gen' / f
        out.parent.mkdir(parents=True, exist_ok=True)
        out.write_text(txt)
        srcs.append(out)
    return srcs


def build(kind, d, name=None, out=None, extra=(), libs=()):
    d = Path(d).resolve()
    v = dumpvars(d, extra)
    paths = v.get('.PATH', [])
    fl = cflags_of(v) + ['-I' + str(d)]
    lib = name or (v['LIB'][0] if v.get('LIB') else None)
    prog = v['PROG'][0] if v.get('PROG') else d.name
    outdir = OBJ / 'build' / (f'lib{lib}' if kind == 'lib' else
                              f'lib{lib}_pic' if kind == 'shlib' else prog)
    outdir.mkdir(parents=True, exist_ok=True)

    jobs = []
    generated = {p.name: p for p in gen_hash_helpers(v, outdir, paths, d)}
    allgen = list(dict.fromkeys(v.get('GENERATED', []) +
                                v.get('BUILDFIRST', [])))
    gens = [g for g in allgen if not g.endswith('.h')] + \
        [g for g in allgen if g.endswith('.h')]
    if gens:
        # let OpenBSD's own rules generate them (awk/sh/host tools)
        gdir = outdir / 'gen'
        gdir.mkdir(parents=True, exist_ok=True)
        # rules may name sources as "sibling/file" (vi: common/options.awk)
        for sib in d.parent.iterdir():
            link = gdir / sib.name
            if sib.is_dir() and not link.exists():
                link.symlink_to(sib)
        cross = ' '.join(BASE[:5] + ['-D__OpenBSD__'])
        env = dict(os.environ, MAKEOBJDIR=str(gdir))
        gvars = ['CC=' + cross, 'CPP=' + cross + ' -E', 'HOSTCC=cc',
                 'AWK=awk', 'YACC=' + str(OBJ / 'host' / 'yacc'),
                 'HOSTCFLAGS=-O1 -I' + str(d) + ' -I' + str(gdir)]
        r = subprocess.run(['bmake', '-m', str(MK), '-C', str(d),
                            'MACHINE=arm64', 'MACHINE_ARCH=aarch64',
                            'MACHINE_CPU=aarch64', *gvars, *extra, *gens],
                           env=env, capture_output=True, text=True)
        if r.returncode:
            sys.exit(f'generating {gens} failed:\n{r.stdout}\n{r.stderr}')
        for g in gens:
            if (gdir / g).exists():
                generated[g] = gdir / g
        fl = fl + ['-I' + str(gdir)]
    for s in v.get('SRCS', []):
        if s.endswith('.h'):
            continue
        if s.endswith('.y') or s.endswith('.l'):
            src = find(s, paths, d)
            gen = outdir / 'gen' / (Path(s).stem + '.c')
            gen.parent.mkdir(parents=True, exist_ok=True)
            # YFLAGS/LFLAGS carry symbol prefixes (libpcap: -ppcap_yy)
            yfl = [f for f in v.get('YFLAGS', []) if f != '-d']
            if s.endswith('.y'):
                # OpenBSD's own yacc (host build, tools/mksysroot.sh):
                # bison defines YYBISON, which libpcap's grammar tests
                hy = OBJ / 'host' / 'yacc'
                if hy.exists():
                    e = run([str(hy), '-d'] + yfl + ['-o', str(gen),
                                                     str(src)])
                elif subprocess.run(['which', 'byacc'], capture_output=True
                                    ).returncode == 0:
                    e = run(['byacc', '-d'] + yfl + ['-o', str(gen),
                                                     str(src)])
                else:
                    e = run(['bison', '-y', '-d'] + yfl + ['-o', str(gen),
                                                           str(src)])
                hdr = gen.with_suffix('.h')
                if hdr.exists():
                    (outdir / 'gen' / (Path(s).stem + '.h')).write_bytes(
                        hdr.read_bytes())
                    (outdir / 'gen' / 'y.tab.h').write_bytes(hdr.read_bytes())
                    (outdir / 'gen' / (Path(s).stem + '.tab.h')).write_bytes(
                        hdr.read_bytes())
            else:
                e = run(['flex'] + v.get('LFLAGS', []) + ['-o', str(gen),
                                                          str(src)])
            if e:
                sys.exit(e)
            fl = fl + ['-I' + str(outdir / 'gen')]
            jobs.append((gen, outdir / (Path(s).stem + '.o'), None))
            continue
        src = generated.get(s) or find(s, paths, d)
        if src is None and s == 'manual.c':
            # disklabel/fdisk embed their man page (needs mandoc): stub it
            src = outdir / 'gen' / 'manual.c'
            src.parent.mkdir(parents=True, exist_ok=True)
            src.write_text('const unsigned char manpage[] = "see the '
                           'manual page\\n";\nconst int manpage_sz = '
                           'sizeof(manpage);\n')
        if src is None and s.endswith('.c'):
            # a source made by a rule of the Makefile (libpcap's version.c)
            gdir = outdir / 'gen'
            gdir.mkdir(parents=True, exist_ok=True)
            r = subprocess.run(['bmake', '-m', str(MK), '-C', str(d),
                                'MACHINE=arm64', 'HOSTCC=cc',
                                'HOSTCFLAGS=-O1 -DHAS_ISBLANK -I' + str(d) +
                                ' -I' + str(gdir), *extra, s],
                               env=dict(os.environ, MAKEOBJDIR=str(gdir)),
                               capture_output=True, text=True)
            if r.returncode == 0 and (gdir / s).exists():
                src = gdir / s
        if src is None:
            print(f'warning: {s} not found', file=sys.stderr)
            continue
        jobs.append((src, outdir / (Path(s).stem + '.o'), None))
    # objects listed only in OBJS (e.g. libc's _atomic_lock.o)
    have = {o.stem for _, o, _ in jobs}
    stubs = {o[:-2] for k in ('ASM', 'ASM_NOERR', 'PSEUDO', 'PSEUDO_NOERR',
                              'HIDDEN') for o in v.get(k, [])}
    for o in v.get('OBJS', []):
        stem = o[:-2] if o.endswith('.o') else None
        if not stem or stem in have or stem in stubs:
            continue
        for ext in ('.c', '.S', '.s'):
            src = find(stem + ext, paths, d)
            if src:
                jobs.append((src, outdir / (stem + '.o'), None))
                have.add(stem)
                break
    ainc = v.get('AINC', [])
    jobs = [(a, b, fl + (ainc if a.suffix in ('.S', '.s') else []))
            for a, b, _ in jobs]
    if kind in ('lib', 'shlib') and v.get('ASM') is not None:
        jobs += gen_syscalls(v, outdir, fl, v.get('AINC', []))

    errors = 0
    with cf.ThreadPoolExecutor(JOBS) as ex:
        futs = {ex.submit(compile_one, s, o, f): s for s, o, f in jobs}
        for fu in cf.as_completed(futs):
            e = fu.result()
            if e:
                errors += 1
                print(f'--- {futs[fu].name}\n{e}', file=sys.stderr)
    objs = [str(o) for _, o, _ in jobs]
    if errors:
        sys.exit(f'{errors} compile errors in {d}')

    if kind == 'shlib':
        return link_shlib(v, d, lib, objs, out)
    if kind == 'lib':
        a = out or (LIBDIR / f'lib{lib}.a')
        Path(a).unlink(missing_ok=True)
        e = run(['llvm-ar', 'rcs', str(a)] + objs)
        if e:
            sys.exit(e)
        print(f'{a}: {len(objs)} objects')
        return a

    # program: static link
    out = Path(out or (OBJ / 'root' / 'bin' / prog))
    out.parent.mkdir(parents=True, exist_ok=True)
    ldadd = []
    for x in v.get('LDADD', []) + list(libs):
        if x.startswith('-l') or x.startswith('-L'):
            ldadd.append(x)
    crt = [str(LIBDIR / f) for f in ('crt0.o', 'crtbegin.o')]
    cmd = ['ld.lld', '-static', '--no-pie', '-z', 'max-page-size=4096',
           '-L', str(LIBDIR), '-o', str(out)] + crt + objs + ldadd + \
        ['-lc', '-lcompiler_rt', str(LIBDIR / 'crtend.o')]
    e = run(cmd)
    if e:
        sys.exit(e)
    print(f'{out}')
    return out


def link_shlib(v, d, lib, objs, out):
    """libX.so.MAJOR.MINOR, OpenBSD style: version script from the
    library's Symbols.list (libc) or Symbols.map, crtbeginS/crtendS."""
    ver = dict(l.strip().split('=') for l in (d / 'shlib_version').read_text(
    ).splitlines() if '=' in l and not l.startswith('#'))
    so = f'lib{lib}.so.{ver["major"]}.{ver["minor"]}'
    vs = None
    lists = [d / 'Symbols.list', d / 'arch' / 'aarch64' / 'Symbols.list']
    if lists[0].exists():
        vs = OBJ / 'build' / f'lib{lib}_pic' / 'Symbols.map'
        body = ['{', '\tglobal:']
        for f in lists:
            if f.exists():
                for l in f.read_text().splitlines():
                    body.append('\t\t' + (l + ';' if re.match(r'[._a-zA-Z]', l)
                                           else l))
        body += ['', '\tlocal:', '\t\t*;', '};']
        vs.write_text('\n'.join(body) + '\n')
    elif (d / 'Symbols.map').exists():
        vs = d / 'Symbols.map'
    out = Path(out or (LIBDIR / so))
    cmd = ['ld.lld', '-shared', '-soname', so, '-z', 'max-page-size=4096',
           '-z', 'now', '--undefined-version', '-L', str(LIBDIR),
           '-o', str(out)]
    # libc defines atexit and __guard_local itself: no crt*S around it
    crtb = [] if lib == 'c' else [str(LIBDIR / 'crtbeginS.o')]
    crte = [] if lib == 'c' else [str(LIBDIR / 'crtendS.o')]
    cmd += crtb + objs
    if lib == 'c':
        cmd += ['-z', 'initfirst']
    else:
        cmd += ['-lc']
    if vs:
        cmd += ['--version-script', str(vs)]
    cmd += ['-lcompiler_rt'] + crte
    e = run(cmd)
    if e:
        sys.exit(e)
    print(f'{out}: {len(objs)} objects')
    return out


def main():
    global PIC
    ap = argparse.ArgumentParser()
    ap.add_argument('kind', choices=['lib', 'shlib', 'prog'])
    ap.add_argument('dir')
    ap.add_argument('--name')
    ap.add_argument('--out')
    ap.add_argument('-D', action='append', default=[],
                    help='bmake variable overrides')
    ap.add_argument('-l', action='append', default=[], dest='libs')
    ap.add_argument('--hard', action='store_true',
                    help='all of malloc\'s checks (patches/openbsd fmalloc.h)')
    a = ap.parse_args()
    PIC = a.kind == 'shlib'
    d = Path(a.dir)
    if not d.is_absolute():
        d = SRC / d
    build(a.kind, d, a.name, a.out, [f'-D{x}' if '=' not in x else x
                                     for x in a.D],
          [f'-l{x}' for x in a.libs] +
          ([str(ROOT / 'obj/build/hard.o')] if a.hard else []))


if __name__ == '__main__':
    main()
