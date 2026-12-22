#!/usr/bin/env python3
"""Record unoq in QEMU and draw the recording.  Needs pyte and Pillow
(uvx --with pyte --with pillow python tools/media/terminal.py ...).

  record INPUT SECS OUT.json      boot, type INPUT at the shell, keep timestamps
  gif REC.json OUT.gif [SPEED]    the recording as an animation
  png REC.json OUT.png            the last screen

Nothing is retyped or edited: the pictures show what the console printed.
"""
import functools, json, os, subprocess, sys, time

import pyte
from PIL import Image, ImageDraw, ImageFont

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.realpath(__file__))))
COLS, ROWS = 124, 36
BG, BAR, TEXT, DIM = '#0b0e14', '#121720', '#dee5f0', '#8c99ad'
NAMED = {'black': '#1c2330', 'red': '#eb6263', 'green': '#5cd692', 'brown': '#d28e05',
         'blue': '#4a9eff', 'magenta': '#e24d8b', 'cyan': '#00a888', 'white': '#dee5f0'}


class Screen(pyte.Screen):
    # pyte does not take tmux's private variants of these
    def report_device_status(self, *a, **k): pass
    def report_device_attributes(self, *a, **k): pass


@functools.cache
def font(size, bold=False):
    r = subprocess.run(['fc-match', '-f', '%{file}', 'JetBrains Mono:style=' + ('Bold' if bold else 'Regular')],
                       capture_output=True, text=True)
    return ImageFont.truetype(r.stdout, size)


def record(inp, secs, out):
    """tools/qemu-run.sh, keeping carriage returns and the time of each chunk."""
    with open(os.path.join(ROOT, 'tools', 'qemu-run.sh')) as f:
        script = f.read().replace("stdbuf -o0 tr -d '\\r' | tee", 'tee').replace(
            'cd "$(dirname "$0")/.."', f'cd "{ROOT}"')
    p = subprocess.Popen(['sh', '-c', script, 'sh', str(secs), os.path.abspath(inp)],
                         stdout=subprocess.PIPE, stdin=subprocess.DEVNULL)
    t0, rec = time.monotonic(), []
    while data := os.read(p.stdout.fileno(), 65536):
        rec.append((round(time.monotonic() - t0, 2), data.decode('latin-1')))
    p.wait()
    with open(out, 'w') as f:
        json.dump(rec, f)


def load(path):
    """The recording from the kernel's first line to the end of the run."""
    with open(path) as f:
        rec = json.load(f)
    text = ''.join(d for _, d in rec)
    start = text.index('efiboot: starting')
    stop = text.rfind('qemu-system-aarch64: terminating')
    out, pos = [], 0
    for t, d in rec:
        a, b = max(start - pos, 0), len(d) if stop < 0 else min(len(d), stop - pos)
        pos += len(d)
        if a < b:
            out.append((t, d[a:b].encode('latin-1')))
    return out


def draw(screen, scale=2):
    fs = 13 * scale
    cw, lh = font(fs).getlength('M'), int(fs * 1.38)
    pad, bar = 16 * scale, 30 * scale
    img = Image.new('RGB', (int(cw * COLS) + 2 * pad, lh * ROWS + 2 * pad + bar), BG)
    d = ImageDraw.Draw(img)
    d.rectangle((0, 0, img.width, bar), fill=BAR)
    d.text((pad, bar // 2), 'unoq in QEMU, serial console', font=font(11 * scale), fill=DIM, anchor='lm')
    color = lambda c, default: default if c == 'default' else NAMED.get(c.replace('bright', ''), '#' + c if len(c) == 6 else default)
    for y in range(ROWS):
        for x in range(COLS):
            ch = screen.buffer[y][x]
            fg, bg = color(ch.fg, TEXT), color(ch.bg, None)
            if ch.reverse:
                fg, bg = bg or BG, fg
            X, Y = pad + x * cw, bar + pad + y * lh
            if bg:
                d.rectangle((X, Y, X + cw, Y + lh), fill=bg)
            if ch.data in '│─├┤┬┴┼┌┐└┘' and ch.data:
                mx, my = X + cw / 2, Y + lh / 2
                for on, box in ((ch.data in '│├┤┴┼└┘', (mx, Y, mx, my)), (ch.data in '│├┤┬┼┌┐', (mx, my, mx, Y + lh)),
                                (ch.data in '─┤┬┴┼┐┘', (X, my, mx, my)), (ch.data in '─├┬┴┼┌└', (mx, my, X + cw, my))):
                    if on:
                        d.line(box, fill=fg, width=scale)
            elif ch.data.strip():
                d.text((X, Y), ch.data, font=font(fs, ch.bold), fill=fg)
    return img


def new():
    s = Screen(COLS, ROWS)
    s.set_mode(pyte.modes.LNM)      # the early boot console sends bare newlines
    return s, pyte.ByteStream(s)


def gif(src, out, speed=1.0, fps=5, idle=0.8):
    rec = load(src)
    screen, stream = new()
    shots, durs, last, key = [], [], rec[0][0], None
    for i, (t, data) in enumerate(rec):
        stream.feed(data)
        nxt = rec[i + 1][0] if i + 1 < len(rec) else t + 2.5
        if nxt - last < 1 / fps:
            continue
        ms = int(min(nxt - last, idle if i + 1 < len(rec) else 3) * 1000 / speed)
        last = nxt
        img = draw(screen, 1)
        if key == img.tobytes():
            durs[-1] += ms
            continue
        key = img.tobytes()
        shots.append(img.quantize(64, dither=Image.Dither.NONE))
        durs.append(ms)
    shots[0].save(out, save_all=True, append_images=shots[1:], duration=durs, loop=0, optimize=True)
    print(f'{out}: {len(shots)} frames, {sum(durs) / 1000:.0f} s, {os.path.getsize(out) // 1024} KiB')


def png(src, out):
    screen, stream = new()
    for _, data in load(src):
        stream.feed(data)
    draw(screen).save(out, optimize=True)


if __name__ == '__main__':
    a = sys.argv[1:]
    if a[:1] == ['record'] and len(a) == 4:
        record(a[1], int(a[2]), a[3])
    elif a[:1] == ['gif'] and len(a) in (3, 4):
        gif(a[1], a[2], float(a[3]) if len(a) == 4 else 1.0)
    elif a[:1] == ['png'] and len(a) == 3:
        png(a[1], a[2])
    else:
        sys.exit(__doc__)
