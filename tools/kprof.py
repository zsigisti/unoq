#!/usr/bin/env python3
"""kprof.py: name the samples of the kernel's profiler (sys/kern/kern_prof.c).

  board:  echo 1 > /dev/kprof; PROGRAM; echo 0 > /dev/kprof; cat /dev/kprof > /tmp/p
  host:   tools/kprof.py [-k kernel.elf] [-n LINES] [-c COMM] [-g] p [name=program.elf ...]

Programs are matched by the first 8 letters of their name; static ones only.
-g shows who called the hottest kernel functions.
"""
import argparse, bisect, collections, struct, subprocess

ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
ap.add_argument('-k', default='obj/base/kernel.elf')
ap.add_argument('-n', type=int, default=25)
ap.add_argument('-c')
ap.add_argument('-g', action='store_true')
ap.add_argument('file')
ap.add_argument('elf', nargs='*')
a = ap.parse_args()


class Syms:
    def __init__(self, elf):
        self.t = sorted((int(f[0], 16), f[2]) for f in
                        (l.split() for l in subprocess.check_output(['nm', elf], text=True).splitlines())
                        if len(f) == 3 and f[1] in 'tTwW' and not f[2].startswith('$'))
        self.k = [x[0] for x in self.t]

    def __call__(self, pc):
        i = bisect.bisect_right(self.k, pc) - 1
        return self.t[i][1] if i >= 0 and pc - self.k[i] < 1 << 20 else hex(pc)


kern = Syms(a.k)
progs = {}
for e in a.elf:
    n, f = e.split('=', 1)
    progs[n[:8]] = Syms(f)

comms, funcs, callers = collections.Counter(), collections.Counter(), collections.defaultdict(collections.Counter)
data = open(a.file, 'rb').read()
total = 0
for r in struct.iter_unpack('<QQ4QIHH8s', data[:len(data) // 64 * 64]):
    pc, lr, up, user, comm = r[0], r[1], r[2:6], r[8], r[9].split(b'\0')[0].decode('latin1')
    if a.c and comm != a.c[:8]:
        continue
    total += 1
    comms[comm, 'user' if user else 'kernel'] += 1
    if user:
        funcs[comm, progs[comm](pc) if comm in progs else '?'] += 1
    else:
        f = kern(pc)
        funcs['kernel', f] += 1
        # a leaf has not saved lr: the first frame may be its caller's
        chain = [f]
        for x in (lr,) + up:
            n = kern(x) if x else None
            if n and n != chain[-1]:
                chain.append(n)
        callers[f][' < '.join(chain[1:5])] += 1
print(f'{total} samples')
for (c, m), n in comms.most_common(12):
    print(f'{100 * n / total:6.1f}%  {c} {m}')
print()
for (c, f), n in funcs.most_common(a.n):
    print(f'{100 * n / total:6.1f}%  {c:9} {f}')
    if a.g and c == 'kernel':
        for ch, m in callers[f].most_common(3):
            print(f'            {100 * m / total:5.1f}%  < {ch}')
