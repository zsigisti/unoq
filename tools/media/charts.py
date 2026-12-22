#!/usr/bin/env python3
"""Draw the charts in docs/img from the measured numbers in docs/performance.md.

Every number here is copied from a table in that file; the section and date are
printed on the chart.  When a table changes, change it here and run this again.
Writes SVG, no dependencies.
"""
import math, os
from html import escape

OUT = os.path.join(os.path.dirname(os.path.realpath(__file__)), '..', '..', 'docs', 'img')
BG, PANEL, GRID, TEXT, DIM = '#0b0e14', '#121720', '#262f3e', '#dee5f0', '#8c99ad'
BLUE, ORANGE, GREY = '#338ced', '#e76624', '#5b6778'
FONT = "font-family=\"'JetBrains Mono','DejaVu Sans Mono',Menlo,Consolas,monospace\""


class Svg:
    def __init__(self, w, h, title, sub):
        self.w, self.h = w, h
        self.o = [f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {w} {h}" width="{w}" '
                  f'height="{h}" role="img" aria-label="{escape(title)}" {FONT}>',
                  f'<rect width="{w}" height="{h}" rx="12" fill="{BG}"/>']
        self.text(32, 46, title, 20, TEXT, weight=700)
        self.text(32, 72, sub, 13, DIM)

    def text(self, x, y, s, size=13, fill=TEXT, anchor='start', weight=400):
        self.o.append(f'<text x="{x:.1f}" y="{y:.1f}" font-size="{size}" fill="{fill}" '
                      f'text-anchor="{anchor}" font-weight="{weight}">{escape(s)}</text>')

    def bar(self, x0, x1, y, h, fill):
        """A horizontal bar from x0 (square end) to x1 (rounded end)."""
        r = min(4, abs(x1 - x0) / 2)
        s = 1 if x1 >= x0 else -1
        self.o.append(f'<path fill="{fill}" d="M{x0:.1f} {y}H{x1 - s * r:.1f}Q{x1:.1f} {y} {x1:.1f} {y + r}'
                      f'V{y + h - r}Q{x1:.1f} {y + h} {x1 - s * r:.1f} {y + h}H{x0:.1f}Z"/>')

    def line(self, x0, y0, x1, y1, stroke=GRID):
        self.o.append(f'<path d="M{x0:.1f} {y0:.1f}L{x1:.1f} {y1:.1f}" stroke="{stroke}"/>')

    def save(self, name):
        with open(os.path.join(OUT, name), 'w') as f:
            f.write('\n'.join(self.o + ['</svg>', '']))


def versus_linux():
    # (what, unoq, linux, unit, higher is better); ranges use their midpoint
    data = [
        ('mmap + munmap 64 KiB', 3.75, 13.9, 'us', 0),
        ('pipe round trip', 6.3, 16.95, 'us', 0),
        ('fork + exec + wait', 1062, 1992, 'us', 0),
        ('eMMC random 4K read', 178.5, 213, 'us', 0),
        ('system call', 293, 342, 'ns', 0),
        ('TCP host to board', 33.15, 29.4, 'MiB/s', 1),
        ('CPU score, 4 threads', 428, 429, '', 1),
        ('TCP board to host', 38.8, 43.15, 'MiB/s', 1),
        ('memory, STREAM add', 3.285, 3.685, 'GB/s', 1),
        ('page fault, anonymous', 1076, 434.5, 'ns', 0),
        ('fork + wait', 752, 241.5, 'us', 0),
        ('wake after 2 ms sleep', 1002, 59, 'us', 0),
        ('page fault, cached file', 22.45, 0.79, 'us', 0),
    ]
    s = Svg(1100, 660, 'unoq against stock Linux on the same board',
            'How many times faster the winner is, log scale. Board, 2026-12-20, midpoints of two runs.')
    x0, unit, top, step = 610, 62, 140, 36
    s.line(x0, top - 12, x0, top + step * len(data) - 6, GREY)
    s.text(x0 - 12, top - 24, 'Linux faster', 13, TEXT, 'end', 700)
    s.text(x0 + 12, top - 24, 'unoq faster', 13, TEXT, 'start', 700)
    for i, (what, u, l, un, hi) in enumerate(data):
        r = u / l if hi else l / u
        y = top + i * step
        x = x0 + math.log2(r) * unit
        s.text(32, y + 15, what)
        if abs(math.log2(r)) > .02:
            s.bar(x0, x, y + 2, 18, BLUE if r > 1 else ORANGE)
        label = 'tie' if abs(math.log2(r)) < .02 else f'{max(r, 1 / r):.1f}x' if max(r, 1 / r) < 10 else f'{max(r, 1 / r):.0f}x'
        s.text(x + (8 if r >= 1 else -8), y + 16, label, 13, TEXT, 'start' if r >= 1 else 'end', 700)
        s.text(1068, y + 15, f'{u:g} vs {l:g} {un}'.strip(), 12, DIM, 'end')
    s.text(1068, top - 24, 'unoq vs Linux', 12, DIM, 'end')
    s.text(32, 636, 'Source: docs/performance.md, "Compared with stock Linux". Linux is Arduino\'s own 7.0 kernel.', 12, DIM)
    s.save('versus-linux.svg')


def before_after():
    data = [
        ('eMMC sequential read', 43.5, 248.5, 'MB/s', 1, 'HS400 bus mode'),
        ('LZ4 compression', 310, 912, 'MB/s', 1, 'Arm Optimized Routines in libc'),
        ('fork + wait, small process', 143, 43, 'us', 0, 'page tables walked once'),
        ('fork + wait, 384 MiB', 79.0, 13.9, 'ms', 0, 'one TLB flush per table'),
        ('sleep wakes late by', 8.0, 1.0, 'ms', 0, 'EEVDF, 1000 Hz tick'),
    ]
    s = Svg(1100, 520, 'What each optimisation bought',
            'Each pair has its own scale, longest bar = the larger value. Measured on the board.')
    s.o.append(f'<rect x="780" y="34" width="12" height="12" rx="3" fill="{GREY}"/>')
    s.text(800, 45, 'before', 13)
    s.o.append(f'<rect x="880" y="34" width="12" height="12" rx="3" fill="{BLUE}"/>')
    s.text(900, 45, 'after', 13)
    for i, (what, a, b, un, hi, why) in enumerate(data):
        y = 108 + i * 76
        s.text(32, y + 18, what, 14, TEXT, weight=700)
        s.text(32, y + 38, why, 12, DIM)
        m = max(a, b)
        for j, (v, c) in enumerate(((a, GREY), (b, BLUE))):
            x = 360 + v / m * 480
            s.bar(360, x, y + j * 24, 20, c)
            s.text(x + 10, y + j * 24 + 15, f'{v:g} {un}', 13)
        r = b / a if hi else a / b
        s.text(1068, y + 30, f'{r:.1f}x', 20, TEXT, 'end', 700)
    s.text(32, 498, 'Source: docs/performance.md, sections CPU and memory, Scheduler, Kernel paths, eMMC.', 12, DIM)
    s.save('optimisations.svg')


def giant_lock():
    # master be1234b, nogiant 2f5518e, Linux 2026-12-20; midpoints
    data = [('getppid, 4 processes', 'M ops/s', 4.98, 7.40, 4.65),
            ('mmap + munmap, 4 processes', 'k ops/s', 309.5, 1023, 337.5),
            ('anonymous faults, 4 threads', 'rounds/s', 1385, 4104, 2055),
            ('fork + wait, 4 processes', 'ops/s', 1160, 3150, 9900)]
    s = Svg(1100, 530, 'Taking the giant lock out of the kernel',
            'Work done per second by 4 cores, higher is better. Board, 2026-12-21; Linux 2026-12-20.')
    for i, (n, c) in enumerate((('giant lock', GREY), ('without it', BLUE), ('Linux', ORANGE))):
        s.o.append(f'<rect x="{690 + i * 135}" y="94" width="12" height="12" rx="3" fill="{c}"/>')
        s.text(710 + i * 135, 105, n, 13)
    for i, (what, un, *v) in enumerate(data):
        y = 128 + i * 92
        s.text(32, y + 28, what, 14, TEXT, weight=700)
        s.text(32, y + 48, un, 12, DIM)
        for j, c in enumerate((GREY, BLUE, ORANGE)):
            x = 360 + v[j] / max(v) * 600
            s.bar(360, x, y + j * 24, 20, c)
            s.text(x + 10, y + j * 24 + 15, f'{v[j]:g}', 13)
    s.text(32, 508, 'Source: docs/performance.md, "Without the giant lock". Each group has its own scale.', 12, DIM)
    s.save('giant-lock.svg')


def architecture():
    s = Svg(1100, 610, 'How unoq fits together', 'One board, two processors. Everything in the blue box is this repository.')
    def box(x, y, w, h, title, lines=(), fill=PANEL, edge=GRID):
        s.o.append(f'<rect x="{x}" y="{y}" width="{w}" height="{h}" rx="8" fill="{fill}" stroke="{edge}"/>')
        s.text(x + 14, y + 25, title, 14, TEXT, weight=700)
        for i, l in enumerate(lines):
            s.text(x + 14, y + 46 + i * 18, l, 12, DIM)
    s.o.append(f'<rect x="32" y="100" width="700" height="430" rx="12" fill="none" stroke="{BLUE}" stroke-width="2"/>')
    s.text(48, 126, 'QRB2210, 4 x Cortex-A53', 13, BLUE, weight=700)
    box(48, 140, 668, 86, 'OpenBSD userland, built unmodified', ['ksh, tmux, tcpdump, dhcpleased, pfctl, libc, libcrypto', 'plus static Linux programs through a translation layer'])
    s.text(382, 246, 'OpenBSD system call interface', 12, DIM, 'middle')
    box(48, 258, 212, 116, 'Processes', ['EEVDF + BORE scheduler', 'threads, kqueue, ptys', 'signals, SysV IPC'])
    box(276, 258, 212, 116, 'Memory', ['copy-on-write fork', 'swap', 'page cache'])
    box(504, 258, 212, 116, 'Files and network', ['FFS on eMMC', "OpenBSD's TCP/IP", 'pf, WireGuard'])
    box(48, 390, 668, 124, 'Drivers', ['eMMC at HS400, USB console and Ethernet, UART, I2C', 'clocks, regulators, GPIO, watchdog, RTC', 'virtio disk and network, so the same kernel boots in QEMU'])
    box(800, 140, 268, 150, 'STM32U585 microcontroller', ['LED matrix, RGB LEDs, pins', 'runs one duo app', 'flashed by unoq over SWD', 'talks over a 7.5 Mbaud link'], edge=ORANGE)
    box(800, 390, 268, 124, 'Your PC', ['USB console', 'Ethernet over USB', 'duo builds and pushes apps'])
    for y in (215, 452):
        s.o.append(f'<path d="M732 {y}H800" stroke="{DIM}" stroke-width="2"/>')
        s.o.append(f'<path d="M740 {y - 5}L732 {y}L740 {y + 5}M792 {y - 5}L800 {y}L792 {y + 5}" fill="none" stroke="{DIM}" stroke-width="2"/>')
    s.text(32, 576, 'About 154k lines of kernel, most of it the imported OpenBSD network stack.', 12, DIM)
    s.save('architecture.svg')


if __name__ == '__main__':
    os.makedirs(OUT, exist_ok=True)
    versus_linux(); before_after(); giant_lock(); architecture()
