#!/usr/bin/env python3
"""docs/img/versus-linux.png, from the tables in docs/performance.md.

Run it after every new measurement.  It also counts the rows and fails when
docs/linux.md or README.md still tell the old result.  Needs matplotlib."""
import os
import re
import sys
import matplotlib
matplotlib.use('Agg')
import matplotlib.pyplot as plt

TOP = os.path.join(os.path.dirname(os.path.realpath(__file__)), '../..')
BLUE, GRAY, INK, INK2 = '#257de0', '#b0b0b0', '#191919', '#666666'

# table (kernel, ram, emmc), its row, the label.  Not here: random 4 KiB reads and
# the 2 ms sleep, whose numbers need the explanation next to them.
SHOW = [('ram', 'Redis: pause when a save starts (150 MB+)', 'Redis: pause when a save starts'),
        ('kernel', 'mmap + munmap, 64 KiB', 'map and unmap 64 KiB'),
        ('kernel', 'fork + exec + wait', 'start a program'),
        ('kernel', 'fork + wait, 256 MiB touched', 'fork a 256 MiB process'),
        ('kernel', 'pipe round trip', 'pipe round trip'),
        ('ram', 'Redis GET', 'Redis GET'),
        ('emmc', 'untar 30 MB (system tar)', 'unpack 30 MB, eMMC'),
        ('emmc', 'SQLite, 1000 inserts, a transaction each', '1000 SQLite inserts, eMMC'),
        ('kernel', 'page fault, cached file', 'page fault, cached file'),
        ('kernel', 'system call (getppid)', 'system call'),
        ('emmc', 'git add + commit, Redis source', 'git add + commit, eMMC'),
        ('kernel', 'raw eMMC sequential read', 'eMMC sequential read'),
        ('ram', 'compile Lua 3 times, 1 job', 'compile Lua'),
        ('emmc', 'SQLite speedtest1, size 20', 'SQLite speed test, eMMC'),
        ('ram', 'zstd decompress', 'zstd decompress'),
        ('kernel', 'CPU score, 4 threads', 'CPU score, 4 threads'),
        ('kernel', 'STREAM triad', 'memory bandwidth'),
        ('emmc', 'git clone', 'git clone, eMMC'),
        ('kernel', 'TCP over USB, board to host', 'TCP over USB')]


def tables(text):
    """{table: {row: ratio}}; 1 is a tie, below 1 Linux is ahead, None has no ratio."""
    today = text[text.index('## unoq and Linux today'):text.index('### Where Linux wins')]
    found = re.findall(r'^\| (?:Measurement|Program) \| unoq \| Linux \| Ahead \|\n\|[-|]+\n((?:\|.*\n)+)',
                       today, re.M)
    if len(found) != 3:
        sys.exit(f'performance.md: 3 tables expected, {len(found)} found')
    out = {}
    for name, body in zip(('kernel', 'ram', 'emmc'), found):
        out[name] = {}
        for line in body.splitlines():
            row, _, _, ahead = [c.strip() for c in line.strip('|').split('|')]
            m = re.fullmatch(r'\*\*(unoq|Linux)(?: ([\d.]+)×)?\*\*', ahead)
            if ahead == 'tie':
                r = 1
            elif m and m[2]:
                r = float(m[2]) if m[1] == 'unoq' else 1 / float(m[2])
            elif m:
                r = None if m[1] == 'unoq' else 0
            else:
                sys.exit(f'performance.md: cannot read "{ahead}" in row "{row}"')
            out[name][row] = r
    return out


def draw(t):
    data = sorted(((label, t[tab][row]) for tab, row, label in SHOW), key=lambda d: -d[1])
    fig, ax = plt.subplots(figsize=(8, 6.2))
    y = range(len(data))
    lo = min(r for _, r in data)
    ax.barh(y, [r - 1 for _, r in data], left=1, height=.55, color=BLUE)
    ties = [i for i in y if data[i][1] == 1]
    ax.plot([1] * len(ties), ties, 'o', color=GRAY, ms=8, clip_on=False, zorder=3)
    for i, (_, r) in enumerate(data):
        ax.annotate('level' if r == 1 else f'{r:.2f}×' if r < 3 else f'{r:.1f}×', (r, i),
                    xytext=(9 if r == 1 else 5 if r > 1 else -5, 0), textcoords='offset points',
                    va='center', ha='left' if r >= 1 else 'right', fontsize=9, color=INK)
    ax.set_yticks(y, [d[0] for d in data], fontsize=9.5, color=INK)
    ax.set_xscale('log')
    ax.set_xlim(1 if lo >= 1 else lo / 1.5, 20)
    ticks = [x for x in (.1, .2, .5, 1, 2, 5, 10) if x >= ax.get_xlim()[0]]
    ax.set_xticks(ticks, [f'{x:g}×' for x in ticks], fontsize=9, color=INK2)
    ax.minorticks_off()
    ax.invert_yaxis()
    ax.grid(axis='x', color='#e6e6e6', lw=.8)
    ax.set_axisbelow(True)
    ax.axvline(1, color=INK2, lw=1)
    for s in ax.spines.values():
        s.set_visible(False)
    ax.tick_params(length=0, pad=8)
    ax.set_xlabel('times as fast as Linux on the same board (log scale)', fontsize=9.5, color=INK2)
    fig.tight_layout()
    fig.savefig(os.path.join(TOP, 'docs/img/versus-linux.png'), dpi=130)


def main():
    t = tables(open(os.path.join(TOP, 'docs/performance.md')).read())
    rows = [r for tab in t.values() for r in tab.values()]
    ties = rows.count(1)
    behind = sum(r is not None and r < 1 for r in rows)
    ahead = len(rows) - ties - behind
    print(f'{len(rows)} rows: unoq ahead in {ahead}, level in {ties}, behind in {behind}')
    draw(t)
    want = {'docs/linux.md': f'ahead in {ahead}, level in {ties} and behind in {behind}',
            'README.md': f'ahead in {ahead} of {len(rows)}'}
    old = [f for f, s in want.items()
           if s not in ' '.join(open(os.path.join(TOP, f)).read().split())]
    for f in old:
        print(f'{f}: does not say "{want[f]}"', file=sys.stderr)
    return bool(old)


if __name__ == '__main__':
    sys.exit(main())
