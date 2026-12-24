#!/usr/bin/env python3
"""Name the malloc call sites in a kmemstat(8) report, or diff two.

usage: tools/kmemsym.py [-k kernel.elf] REPORT            sites, by bytes
       tools/kmemsym.py [-k kernel.elf] BEFORE AFTER      what changed

A report is the saved output of `kmemstat -s` (or `-a`); other lines in
the file (console noise) are ignored, so a captured QEMU log works too:
the first report in it is used, or with -n N the N-th (from 1, negative
counts from the end), as REPORT@N for each file on its own: mem.full@3
mem.full@40 compares two rounds of tests/soak.  Pages taken from the page
allocator directly (page tables, programs' memory, buffers) come as
"pages" lines.  The kernel.elf must be the one that produced the
report (default obj/$PROFILE/kernel.elf).  See docs/leak-audit.md.
"""
import os
import re
import subprocess
import sys

LINE = re.compile(r'^(pages|pagesite|malloc|bucket|bufcache|procs|pool|site) ')


def reports(path):
    """Split a file into kmemstat reports (each starts with 'pages ')."""
    out, cur = [], None
    with open(path, errors='replace') as f:
        for raw in f:
            line = raw.rstrip('\r\n')
            if not LINE.match(line):
                continue
            if line.startswith('pages '):
                cur = []
                out.append(cur)
            if cur is not None:
                cur.append(line)
    return out


def parse(lines):
    """-> (totals, pools, sites, pagesites): dicts keyed by name / address."""
    tot, pools, sites, pgs = {}, {}, {}, {}
    for line in lines:
        w = line.split()
        kind = w[0]
        if kind == 'pool':
            pools[w[1]] = dict(zip(w[2::2], map(int, w[3::2])))
        elif kind == 'site':
            sites[int(w[1], 16)] = dict(zip(w[2::2], map(int, w[3::2])))
        elif kind == 'pagesite':
            pgs[int(w[1], 16)] = int(w[3])
        elif kind == 'bucket':
            tot['bucket' + w[1]] = dict(zip(w[2::2], map(int, w[3::2])))
        else:
            tot[kind] = dict(zip(w[1::2], map(int, w[2::2])))
    return tot, pools, sites, pgs


def symbolize(elf, addrs):
    """address of the return point -> 'func file:line' of the call."""
    if not addrs:
        return {}
    q = '\n'.join('0x%x' % (a - 4) for a in addrs) + '\n'
    try:
        r = subprocess.run(['llvm-symbolizer', '--obj=' + elf,
                            '--functions=short', '--inlining=false',
                            '--relativenames'],
                           input=q, capture_output=True, text=True,
                           check=True)
    except (OSError, subprocess.CalledProcessError) as e:
        print('kmemsym: llvm-symbolizer failed: %s' % e, file=sys.stderr)
        return {a: '?' for a in addrs}
    blocks = r.stdout.strip('\n').split('\n\n')
    names = {}
    for a, b in zip(addrs, blocks):
        parts = b.split('\n')
        func = parts[0] if parts else '?'
        loc = parts[1] if len(parts) > 1 else '?'
        names[a] = '%s %s' % (func, loc)
    return names


def pick(path, n):
    m = re.fullmatch(r'(.+)@(-?\d+)', path)
    if m:
        path, n = m[1], int(m[2])
    rs = reports(path)
    if not rs:
        sys.exit('kmemsym: no kmemstat report in %s' % path)
    try:
        return parse(rs[n - 1 if n > 0 else n])
    except IndexError:
        sys.exit('kmemsym: %s has %d reports' % (path, len(rs)))


def main(argv):
    elf = 'obj/%s/kernel.elf' % os.environ.get('PROFILE', 'base')
    n = 1
    args = []
    i = 0
    while i < len(argv):
        if argv[i] == '-k':
            elf = argv[i + 1]
            i += 2
        elif argv[i] == '-n':
            n = int(argv[i + 1])
            i += 2
        else:
            args.append(argv[i])
            i += 1
    if len(args) not in (1, 2):
        sys.exit(__doc__)
    if len(args) == 1:
        tot, pools, sites, pgs = pick(args[0], n)
        names = symbolize(elf, sorted(set(sites) | set(pgs)))
        for a, c in sorted(pgs.items(), key=lambda kv: -kv[1]):
            print('%8d pages  %s' % (c, names.get(a, '?')))
        for a, s in sorted(sites.items(), key=lambda kv: -kv[1]['bytes']):
            print('%8d obj %10d B peak %7d calls %9d  %s' % (
                s['count'], s['bytes'], s['peak'], s['calls'],
                names.get(a, '?') if a else '(table overflow)'))
        return
    t0, p0, s0, g0 = pick(args[0], n)
    t1, p1, s1, g1 = pick(args[1], n)
    pg0, pg1 = t0.get('pages', {}), t1.get('pages', {})
    m0, m1 = t0.get('malloc', {}), t1.get('malloc', {})
    print('free pages %+d   malloc inuse %+d B   large %+d B   slab pages %+d'
          % (pg1.get('free', 0) - pg0.get('free', 0),
             m1.get('inuse', 0) - m0.get('inuse', 0),
             m1.get('largebytes', 0) - m0.get('largebytes', 0),
             m1.get('slabpages', 0) - m0.get('slabpages', 0)))
    for name in sorted(set(p0) | set(p1)):
        a = p0.get(name, {}).get('inuse', 0)
        b = p1.get(name, {}).get('inuse', 0)
        if a != b:
            print('pool %-12s inuse %+d (%d -> %d)' % (name, b - a, a, b))
    moved = [a for a in set(g0) | set(g1) if g0.get(a, 0) != g1.get(a, 0)]
    names = symbolize(elf, sorted(moved))
    for a in sorted(moved, key=lambda a: g0.get(a, 0) - g1.get(a, 0)):
        print('pages %+6d (now %d)  %s' % (g1.get(a, 0) - g0.get(a, 0),
                                           g1.get(a, 0), names.get(a, '?')))
    changed = {}
    for a in set(s0) | set(s1):
        c0 = s0.get(a, {}).get('count', 0)
        c1 = s1.get(a, {}).get('count', 0)
        b0 = s0.get(a, {}).get('bytes', 0)
        b1 = s1.get(a, {}).get('bytes', 0)
        if c0 != c1 or b0 != b1:
            changed[a] = (c1 - c0, b1 - b0, c1)
    names = symbolize(elf, sorted(changed))
    for a, (dc, db, c1) in sorted(changed.items(), key=lambda kv: -kv[1][1]):
        print('site %+6d obj %+9d B (now %d)  %s' % (
            dc, db, c1, names.get(a, '?') if a else '(table overflow)'))


if __name__ == '__main__':
    main(sys.argv[1:])
