#!/usr/bin/env python3
"""table.py <unoq result>... -- <linux bench.log>...: Markdown tables, medians.

Runs that failed are dropped, never averaged in.  A row needs both systems.
Under 3 % is a tie, and so is under 10 % when the ranges overlap; more than that
with overlapping ranges is 'unclear', with the side that has the better median.
"""
import re, statistics as st, sys

RATE = {'redis'}
ROWS = [
 ('zstd-3-1thread', 'zstd -3, 30 MB'), ('zstd-10-4threads', 'zstd -10, 4 threads'),
 ('zstd-decompress', 'zstd decompress'), ('lua-cpu', 'Lua: trees, sort, strings, floats'),
 ('compile-sqlite', 'compile SQLite (tcc, one file)'),
 ('build-lua-x3-1job', 'compile Lua 3 times, 1 job'), ('build-lua-x3-4jobs', 'compile Lua 3 times, 4 jobs'),
 ('script-500-programs', 'shell script, 500 programs and 500 `$(...)`'),
 ('git-add-commit', 'git add + commit, Redis source'), ('git-status', 'git status'),
 ('git-clone', 'git clone'), ('git-gc', 'git gc'), ('grep-tree', 'git grep'),
 ('sqlite-speedtest', 'SQLite speedtest1, size 20'), ('sqlite-1000-inserts', 'SQLite, 1000 inserts, a transaction each'),
 ('untar', 'untar 30 MB (system tar)'), ('untar-sync', 'untar 30 MB + sync'), ('remove-tree', 'remove the tree + sync'),
 ('cold-git-status', 'git status, nothing cached'), ('cold-grep-tree', 'git grep, nothing cached'),
 ('cold-read-30MB', 'read 30 MB, not cached'),
]
REDIS = [('plain SET', 'Redis SET'), ('plain GET', 'Redis GET'), ('plain LPUSH', 'Redis LPUSH'),
 ('plain LRANGE_100 (first 100 elements)', 'Redis LRANGE 100'),
 ('pipe16 SET', 'Redis SET, 16 per request'), ('pipe16 GET', 'Redis GET, 16 per request')]

def load(files):
    d = {'ram': {}, 'disk': {}}
    for f in files:
        part, last = 'ram', {}
        for l in open(f, errors='replace'):
            l = l.strip()
            if l == '== disk': part = 'disk'
            m = re.match(r'RT (\S+)\s+(.*)', l)
            if m:
                v = [float(x) for x in m[2].split() if re.fullmatch(r'[\d.]+', x)]
                d[part].setdefault(m[1], []).extend(v)
                last[m[1]] = len(v)
            # the output check came out wrong: those runs don't count
            m = re.match(r'CK (\S+) WRONG', l)
            if m and last.get(m[1]):
                del d[part][m[1]][-last[m[1]]:]
                last[m[1]] = 0
            m = re.match(r'RB (\S+) "([^"]+)","([\d.]+)"', l)
            if m: d[part].setdefault(m[1] + ' ' + m[2], []).append(float(m[3]))
            m = re.match(r'RV redis-fork-us (\d+)', l)
            if m: d[part].setdefault('redis-fork', []).append(int(m[1]) / 1000)
    return d

def fmt(v, rate):
    if rate: return f'{v:,.0f}/s'.replace(',', ' ')
    return f'{v/1000:.2f} s' if v >= 1000 else f'{v:.0f} ms' if v >= 20 else f'{v:.1f} ms'

def row(name, u, l, rate):
    mu, ml = st.median(u), st.median(l)
    r = mu / ml if rate else ml / mu
    overlap = min(u) <= max(l) and min(l) <= max(u)
    who = 'tie' if abs(r - 1) < .03 or overlap and abs(r - 1) < .1 else \
        f"unclear, {'unoq' if r > 1 else 'Linux'} likely" if overlap else f'**unoq {r:.2f}×**' if r > 1 else f'Linux {1/r:.2f}×'
    rng = lambda v: f'{fmt(st.median(v), rate)} ({fmt(min(v), rate)}-{fmt(max(v), rate)})' if max(v) > min(v) * 1.1 else fmt(st.median(v), rate)
    print(f'| {name} | {rng(u)} | {rng(l)} | {who} |')

i = sys.argv.index('--')
U, L = load(sys.argv[1:i]), load(sys.argv[i + 1:])
for part, title in (('ram', 'In RAM (tmpfs on both)'), ('disk', 'On the eMMC (FFS on unoq, ext4 on Linux)')):
    print(f'\n**{title}**\n\n| Program | unoq | Linux | Ahead |\n|---|---|---|---|')
    for k, n in ROWS:
        if part == 'disk' and k in ('zstd-unpack', 'compile-sqlite'): continue
        if U[part].get(k) and L[part].get(k): row(n, U[part][k], L[part][k], False)
    for k, n in REDIS:
        if U[part].get(k) and L[part].get(k): row(n, U[part][k], L[part][k], True)
    if U[part].get('redis-fork') and L[part].get('redis-fork'):
        row('Redis: pause when a save starts (150 MB+)', U[part]['redis-fork'], L[part]['redis-fork'], False)
