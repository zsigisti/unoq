#!/usr/bin/env python3
"""Name the kernel addresses in any text: waitstat(1), a panic, a hang report.

usage: arduq waitstat | tools/ksym.py [-k kernel.elf]

Every 0xffff... that is a return address in the kernel gets its function and
line behind it.  The kernel.elf must be the one that is running (default
obj/base/kernel.elf).
"""
import re
import subprocess
import sys

ADDR = re.compile(r'0xffff[0-9a-f]{12}\b')


def symbolize(elf, addrs):
    """return address -> 'func file:line', past the inlined lock functions"""
    out = subprocess.run(['llvm-symbolizer', '--obj=' + elf, '--inlining=true',
                          '--functions=short', '--relativenames'],
                         input=''.join('0x%x\n' % (a - 4) for a in addrs),
                         capture_output=True, text=True, check=True).stdout
    names = {}
    for a, block in zip(addrs, out.strip('\n').split('\n\n')):
        lines = block.split('\n')
        frames = list(zip(lines[::2], lines[1::2]))
        frames = [f for f in frames if f[0] not in ('spin_lock', '??')]
        if frames:
            names[a] = '%s %s' % (frames[0][0], frames[0][1].rsplit(':', 1)[0])
    return names


def main():
    elf = 'obj/base/kernel.elf'
    if sys.argv[1:2] == ['-k'] and len(sys.argv) == 3:
        elf = sys.argv[2]
    elif len(sys.argv) > 1:
        sys.exit(__doc__)
    text = sys.stdin.read()
    addrs = sorted({int(a, 16) for a in ADDR.findall(text)})
    names = symbolize(elf, addrs) if addrs else {}
    sys.stdout.write(ADDR.sub(
        lambda m: ' '.join((m[0], names.get(int(m[0], 16), ''))).rstrip(), text))


if __name__ == '__main__':
    main()
