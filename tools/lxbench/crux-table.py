#!/usr/bin/env python3
"""crux-table.py <unoq result>... -- <Linux result or bench.log>...: a Markdown
table of `crux unoq` runs, medians, with the rules of tools/realapps/table.py:
under 3 % is a tie, and so is under 10 % when the ranges overlap."""
import re, statistics as st, sys
from pathlib import Path

N = r'([\d.]+)'
# name, pattern (one number), unit, True: more is better
ROWS = [
 ('CPU score, 1 thread', rf'ST score {N}', '', True),
 ('CPU score, 4 threads', rf'MT score {N}', '', True),
 ('STREAM copy', rf'STREAM copy {N}', 'GB/s', True),
 ('STREAM scale', rf'scale {N}', 'GB/s', True),
 ('STREAM add', rf' add {N}', 'GB/s', True),
 ('STREAM triad', rf'triad {N}', 'GB/s', True),
 ('system call (getppid)', rf'syscall \(getppid\)\s+{N} ns', 'ns', False),
 ('pipe round trip', rf'pipe round trip\s+p50\s+{N}', 'us', False),
 ('pipe round trip, 8 CPU hogs', rf'pipe round trip, load\s+p50\s+{N}', 'us', False),
 ('fork + wait', rf'fork \+ wait\s+p50\s+{N}', 'us', False),
 ('fork + wait, 256 MiB touched', rf'fork \+ wait, 256 MiB\s+p50\s+{N}', 'us', False),
 ('fork + exec + wait', rf'fork \+ exec \+ wait\s+p50\s+{N}', 'us', False),
 ('page fault, anonymous', rf'page fault \(anon\)\s+{N}', 'ns', False),
 ('page fault, cached file', rf'page fault \(file, cached\)\s+{N}', 'ns', False),
 ('mmap + munmap, 64 KiB', rf'mmap \+ munmap 64 KiB\s+{N}', 'us', False),
 ('2 ms sleep wakes late, idle', rf'wake late \([^)]*\), idle\s+p50\s+{N}', 'us', False),
 ('2 ms sleep wakes late, 8 hogs', rf'wake late \([^)]*\), load\s+p50\s+{N}', 'us', False),
 ('UI frame (6 ms of work every 16 ms), 8 hogs', rf'UI frame .*?p50\s+{N}', 'us', False),
 ('UI frames missed, of 300', rf'missed {N}', '', False),
 ('raw eMMC sequential read', rf'raw seq read\s+{N}', 'MB/s', True),
 ('same, 8 CPU hogs', rf'raw seq read, hogs\s+{N}', 'MB/s', True),
 ('raw eMMC, 64 KiB requests', rf'raw seq read, 64K reqs\s+{N}', 'MB/s', True),
 ('raw eMMC, random 4 KiB', rf'raw random 4K read\s+p50\s+{N}', 'us', False),
 ('cached file read, 64 KiB', rf'file read, cached, 64K\s+{N}', 'MB/s', True),
 ('TCP over USB, board to host', rf'board->peer {N}', 'MiB/s', True),
 ('TCP over USB, host to board', rf'peer->board {N}', 'MiB/s', True),
 ('4 processes: getppid', rf'syscall getppid\s+\d+ -> {N}', '/s', True),
 ('4 processes: 1 MiB of anonymous faults', rf'anon faults 1 MiB\s+\d+ -> {N}', '/s', True),
 ('4 threads: 1 MiB of anonymous faults', rf'anon faults, threads\s+\d+ -> {N}', '/s', True),
 ('4 processes: mmap + munmap', rf'mmap\+munmap 64K\s+\d+ -> {N}', '/s', True),
 ('4 processes: fork + wait', rf'fork\+wait\s+\d+ -> {N}', '/s', True),
]

def load(files):
    d = {}
    for f in files:
        for part in Path(f).read_text(errors='replace').split('=== crux unoq')[1:]:
            part = re.sub(r'  +(?=scale|add|triad|MT)', '  ', part)
            part = re.sub(r'([\d.]+) ms', lambda m: f'{float(m[1]) * 1000:g} us', part)
            for name, pat, _, _ in ROWS:
                if m := re.search(pat, part): d.setdefault(name, []).append(float(m[1]))
    return d

def num(x):
    return f'{x:,.0f}'.replace(',', ' ') if x >= 100 else f'{x:g}'

def fmt(v, unit):
    m, sep = num(st.median(v)), '' if unit.startswith('/') or not unit else ' '
    rng = f' ({num(min(v))}-{num(max(v))})' if num(min(v)) != num(max(v)) else ''
    return f'{m}{sep}{unit}{rng}'

i = sys.argv.index('--')
U, L = load(sys.argv[1:i]), load(sys.argv[i + 1:])
print('| Measurement | unoq | Linux | Ahead |\n|---|---|---|---|')
for name, _, unit, more in ROWS:
    u, l = U.get(name), L.get(name)
    if not u or not l: continue
    mu, ml = st.median(u), st.median(l)
    if mu == 0 or ml == 0:
        who = 'tie' if mu == ml else '**unoq**' if (mu > ml) == more else 'Linux'
    else:
        r = mu / ml if more else ml / mu
        overlap = min(u) <= max(l) and min(l) <= max(u)
        who = 'tie' if abs(r - 1) < .03 or overlap and abs(r - 1) < .1 else \
            f"unclear, {'unoq' if r > 1 else 'Linux'} likely" if overlap else \
            f'**unoq {r:.3g}×**' if r > 1 else f'Linux {1/r:.3g}×'
    print(f'| {name} | {fmt(u, unit)} | {fmt(l, unit)} | {who} |')
