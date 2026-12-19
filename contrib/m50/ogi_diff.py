#!/usr/bin/env python3
"""Compare two rawdump "Sensor info dump" files (ML/LOGS/OGI_NN.BIN).

    ogi_diff.py A.BIN B.BIN [--region blob|low|tg|fe|main|all] [--max N] [--find V1,V2]

Regions (fixed layout of the dump, rawdump 2026-12-01):
  low   0x1000..0x40000      DryOS / Canon globals (ctrl 0x123c8, Mem1 0x12748, 0xeedc, 0xef24)
  blob  RAM copy of ROM 0xe19e0000 (sensor lists, TG lists, front end), 64 KB
  tg    TG registers 0xD0406000..0x200, fe  front-end registers 0xD0412200..0x100
  main  0x40000..0x4000000 (large: use --find)
Default: blob, low, tg, fe. Differences are grouped into runs; for the blob each run is named
with its ROM address, so it can be looked up in RE-NOTES.md.
--find V1,V2: addresses where A holds V1 and B holds V2 at the same place (e.g. --find 838,1164).
"""
import sys

import numpy as np

LOW = (0, 0x1000, 0x3f000)
BLOB = (0x3f000, 0x405fc000, 0x10000)
BSTR = (0x4f000, 0x9c4000, 0xa000)
MAIN = (0x59000, 0x40000, 0x3fc0000)
EVF = (0x4019000, 0xd60000, 0x2000)
TG_OFF = 0x4019000 + 0x2000 + 0x100 + 8 * 0x400
FE_OFF = TG_OFF + 0x200


def load(p):
    return np.fromfile(p, dtype='<u4')


def region(buf, r):
    off, base, size = r
    return buf[off // 4:(off + size) // 4], base


def runs(idx, gap=4):
    out, s, e = [], None, None
    for i in idx:
        if s is None or i > e + gap:
            if s is not None:
                out.append((s, e))
            s = i
        e = i
    if s is not None:
        out.append((s, e))
    return out


def show(name, a, b, base, rom_base=None, maxn=60):
    d = np.nonzero(a != b)[0]
    print('== %s: %d words differ' % (name, len(d)))
    for s, e in runs(d)[:maxn]:
        addr = base + 4 * s
        tag = ' (ROM %x)' % (rom_base + 4 * s) if rom_base else ''
        vals = ' '.join('%x:%x/%x' % (base + 4 * i, a[i], b[i]) for i in range(s, min(e + 1, s + 6)) if a[i] != b[i])
        print('  %08x..%08x%s  %s%s' % (addr, base + 4 * e, tag, vals, ' ...' if e - s >= 6 else ''))


def main():
    args = [x for x in sys.argv[1:] if not x.startswith('--')]
    if len(args) < 2:
        print(__doc__)
        return 1
    A, B = load(args[0]), load(args[1])
    if len(A) != len(B):
        print('dumps differ in size (%d / %d bytes): different builds?' % (len(A) * 4, len(B) * 4))
    reg = sys.argv[sys.argv.index('--region') + 1] if '--region' in sys.argv else 'default'
    maxn = int(sys.argv[sys.argv.index('--max') + 1]) if '--max' in sys.argv else 60
    if '--find' in sys.argv:
        v1, v2 = (int(x, 0) for x in sys.argv[sys.argv.index('--find') + 1].split(','))
        for name, r in (('low', LOW), ('main', MAIN), ('blob', BLOB)):
            a, base = region(A, r)
            b, _ = region(B, r)
            n = min(len(a), len(b))
            hits = np.nonzero((a[:n] == v1) & (b[:n] == v2))[0]
            for i in hits[:50]:
                print('%s %08x: %d / %d' % (name, base + 4 * i, v1, v2))
        return 0
    if reg in ('default', 'all', 'blob'):
        a, base = region(A, BLOB)
        b, _ = region(B, BLOB)
        show('blob (RAM copy of ROM 0xe19e0000)', a, b, base, 0xe19e0000, maxn)
    if reg in ('default', 'all', 'low'):
        a, base = region(A, LOW)
        b, _ = region(B, LOW)
        show('low RAM', a, b, base, None, maxn)
    if reg in ('default', 'all', 'tg'):
        show('TG registers', A[TG_OFF // 4:(TG_OFF + 0x200) // 4], B[TG_OFF // 4:(TG_OFF + 0x200) // 4], 0xD0406000, None, maxn)
    if reg in ('default', 'all', 'fe'):
        show('front-end registers', A[FE_OFF // 4:(FE_OFF + 0x100) // 4], B[FE_OFF // 4:(FE_OFF + 0x100) // 4], 0xD0412200, None, maxn)
    if reg in ('all', 'main'):
        a, base = region(A, MAIN)
        b, _ = region(B, MAIN)
        show('main RAM', a, b, base, None, maxn)
    return 0


if __name__ == '__main__':
    sys.exit(main())
