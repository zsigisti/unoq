#!/usr/bin/env python3
"""docs/img/versus-linux.png, from the table "Compared with stock Linux" in
docs/performance.md (midpoints of two runs).  Needs matplotlib."""
import os
import matplotlib
matplotlib.use('Agg')
import matplotlib.pyplot as plt

# what, unoq, linux, higher is better
DATA = [('mmap + munmap 64 KiB', 3.75, 13.9, 0), ('pipe round trip', 6.3, 16.95, 0),
        ('fork + exec + wait', 1062.5, 1992.5, 0), ('eMMC random 4K read', 178.5, 213, 0),
        ('getppid', 293, 342.5, 0), ('TCP host to board', 33.15, 29.4, 1),
        ('CPU score, 4 threads', 428, 429, 1), ('TCP board to host', 38.8, 43.15, 1),
        ('STREAM add', 3.285, 3.685, 1), ('page fault, anonymous', 1076, 434.5, 0),
        ('fork + wait', 752, 241.5, 0), ('wake after 2 ms sleep', 1002, 59, 0),
        ('page fault, cached file', 22.45, 0.79, 0)]
ratio = [u / l if hi else l / u for _, u, l, hi in DATA]
fig, ax = plt.subplots(figsize=(8, 4.6))
ax.barh([d[0] for d in DATA], [r - 1 for r in ratio], left=1, color='0.45', height=.6)
ax.axvline(1, color='black', lw=.8)
ax.set_xscale('log')
ax.set_xticks([1 / 30, .1, 1 / 3, 1, 3, 10], ['1/30', '1/10', '1/3', '1', '3', '10'])
ax.minorticks_off()
ax.set_xlim(1 / 45, 10)
ax.invert_yaxis()
for i, r in enumerate(ratio):
    ax.annotate(f'{r:.2g}' if r >= .1 else f'{r:.2f}', (r, i), xytext=(4 if r >= 1 else -4, 0),
                textcoords='offset points', va='center', ha='left' if r >= 1 else 'right', fontsize=8)
ax.set_xlabel('unoq speed / Linux speed (log scale; right of 1: unoq is faster)')
fig.tight_layout()
fig.savefig(os.path.join(os.path.dirname(os.path.realpath(__file__)), '../../docs/img/versus-linux.png'), dpi=130)
