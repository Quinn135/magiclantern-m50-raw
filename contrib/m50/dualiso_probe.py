#!/usr/bin/env python3
"""Analyze a "Dual ISO probe" take (mlv_lite Sensor gain = Dual ISO probe).

    dualiso_probe.py PROBE.MLV [--period 16] [--frames N]
    dualiso_probe.py --selftest

During the take, CMOS reg 0x2d cycled every second through 00003 (all digits at level 0),
40003, 04003, 00403, 00043 (one digit at level 4) and 44443 (all at 4). A digit that drives a
group of sensor rows or columns makes exactly that group about 4 stops brighter.

For each frame this measures the black-subtracted mean by row phase (row % period) and column
phase, splits the take into segments of steady pattern, and prints each segment's brightness
per phase relative to the darkest segment (the all-0 base). Shoot an evenly lit, defocused,
unclipped wall so only the gain differs.
"""
import os
import shutil
import subprocess
import sys
import tempfile

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from rawstats import tags  # noqa: E402

MLVCRX = os.path.join(HERE, 'mlvcrx', 'mlvcrx')


def load(p):
    off, w, h, bps, black, white = tags(p)
    with open(p, 'rb') as f:
        f.seek(off)
        a = np.frombuffer(f.read(w * h * 2), dtype='<u2').reshape(h, w).astype(np.float64)
    return a - black, white - black


def main():
    if '--selftest' in sys.argv:
        return selftest()
    args = [a for a in sys.argv[1:] if not a.startswith('--')]
    if not args:
        print(__doc__)
        return 1
    period = int(sys.argv[sys.argv.index('--period') + 1]) if '--period' in sys.argv else 16
    nframes = int(sys.argv[sys.argv.index('--frames') + 1]) if '--frames' in sys.argv else 300
    d = tempfile.mkdtemp(prefix='diso_')
    try:
        subprocess.run([MLVCRX, args[0], '--dng', d, '--frames', str(nframes)], check=True,
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        dngs = sorted(f for f in os.listdir(d) if f.lower().endswith('.dng'))
        rows, cols, means = [], [], []
        for f in dngs:
            a, sat = load(os.path.join(d, f))
            h, w = a.shape
            y0 = (h // 8) // period * period          # row phases stay relative to the frame top
            x0 = (w // 8) // period * period
            c = a[y0:h * 7 // 8, x0:w * 7 // 8]
            c = c[:c.shape[0] // period * period, :c.shape[1] // period * period]
            rows.append(c.reshape(-1, period, c.shape[1]).mean(axis=(0, 2)))
            cols.append(c.reshape(c.shape[0], -1, period).mean(axis=(0, 1)))
            means.append(c.mean())
            os.remove(os.path.join(d, f))
    finally:
        shutil.rmtree(d, ignore_errors=True)

    step = 24
    try:
        info = subprocess.run([MLVCRX, args[0], '--info'], capture_output=True, text=True).stdout
        import re
        m = re.search(r'\(([0-9.]+) fps', info)
        if m:
            step = max(1, int(round(float(m.group(1)))))   # the pattern changes every second
    except OSError:
        pass
    return analyze(np.array(means), np.array(rows), np.array(cols), period, step)


PATTERNS = ['0000', '4000', '0400', '0040', '0004', '4444']   # the camera's cycle, 1 s each
DIGITS = ['A (0x4000)', 'B (0x0400)', 'C (0x0040)', 'D (0x0004)']


def analyze(means, rows, cols, period, step=24):
    if len(means) < 4:
        print('too few frames')
        return 1
    # segments: split where the row-phase signature changes a lot
    sig = np.log2(np.maximum(rows, 1e-3))
    segs, start = [], 0
    for i in range(1, len(sig)):
        if np.abs(sig[i] - sig[i - 1]).max() > 0.5:
            segs.append((start, i)); start = i
    segs.append((start, len(sig)))
    segs = [s for s in segs if s[1] - s[0] >= 3]
    if not segs:
        print('no steady segments')
        return 1
    seg_mean = [means[s[0]:s[1]].mean() for s in segs]
    bi = int(np.argmin(seg_mean))
    base = segs[bi]
    br = rows[base[0]:base[1]].mean(axis=0)
    bc = cols[base[0]:base[1]].mean(axis=0)
    print('%d frames, %d steady segments; base (darkest) = frames %d-%d, mean %.1f' %
          (len(means), len(segs), base[0], base[1] - 1, seg_mean[bi]))
    print('stops brighter than base, by row %% %d and column %% %d:' % (period, period))
    res = []
    for k, s in enumerate(segs):
        r = np.log2(np.maximum(rows[s[0]:s[1]].mean(axis=0), 1e-3) / np.maximum(br, 1e-3))
        c = np.log2(np.maximum(cols[s[0]:s[1]].mean(axis=0), 1e-3) / np.maximum(bc, 1e-3))
        res.append((s, r, c))
        print('  frames %3d-%3d  overall %+.2f' % (s[0], s[1] - 1, np.log2(seg_mean[k] / seg_mean[bi])))
        print('     rows: ' + ' '.join('%+.1f' % x for x in r))
        print('     cols: ' + ' '.join('%+.1f' % x for x in c))

    # verdict, by time (2026-12-01: neighbouring patterns that look alike, e.g. 0000 and a digit
    # that drives nothing, merge into one segment and shifted every label by one). The camera
    # cycles 0000, A, B, C, D, 4444, one second each: anchor on an all-digits segment (every row
    # up) and read each digit one, two, three, four seconds before it (or after the next 0000).
    print('\nVerdict (by time: each pattern lasts 1 s = %d frames, anchored on the all-digits pattern):' % step)
    n = len(means)
    full = [(s, r) for (s, r, c) in res if r.min() > 2.0 and s[1] - s[0] >= max(3, step // 2)]
    rows_of = {}
    if not full:
        print('  no all-digits segment found (record 10 s or more of an evenly lit scene)')
    else:
        s4 = full[0][0]
        tc = (s4[0] + s4[1]) // 2
        win = max(1, step // 4)
        def rel(center, basec):
            a, b = center - win, center + win + 1
            ba, bb = basec - win, basec + win + 1
            if a < 0 or b > n or ba < 0 or bb > n:
                return None
            return np.log2(np.maximum(rows[a:b].mean(axis=0), 1e-3) / np.maximum(rows[ba:bb].mean(axis=0), 1e-3))
        for d in range(1, 5):
            r = None
            for center, basec in ((tc - (5 - d) * step, tc - 5 * step), (tc + (d + 1) * step, tc + step),
                                  (tc - (5 - d) * step, tc + step), (tc + (d + 1) * step, tc - 5 * step)):
                r = rel(center, basec)
                if r is not None:
                    break
            if r is None:
                print('  digit %s: not in the take (record 10 s or more)' % DIGITS[d - 1])
                continue
            up = [i for i in range(period) if r[i] > 1.0]
            if up and len(up) < period:
                where = 'rows %% %d in {%s}' % (period, ','.join(map(str, up)))
            elif up:
                where = 'the whole frame'
            else:
                where = 'nothing visible'
            rows_of[d - 1] = set(up)
            print('  digit %s -> %s (%+.1f stops on those)' % (DIGITS[d - 1], where, r.max()))
    # which digit pairs split the rows into two interleaved halves with both Bayer row colours
    live = [d for d in rows_of if rows_of[d]]
    if len(rows_of) == 4 and len(live) >= 2:
        best = None
        for hi in ((2, 3), (0, 1), (0, 2), (1, 3), (0, 3), (1, 2), (2,), (1,), (3,), (0,)):
            hrows = set().union(*(rows_of[d] for d in hi))
            lrows = set().union(*(rows_of[d] for d in live if d not in hi))
            if not hrows or not lrows:
                continue
            if hrows & lrows or len(hrows | lrows) != period:
                continue
            if not ({r % 2 for r in hrows} == {0, 1} and {r % 2 for r in lrows} == {0, 1}):
                continue
            best = hi
            break
        if best:
            nib = sum(4 << (4 * (3 - d)) for d in best)
            ok = all((0x0044 >> (4 * (3 - d))) & 0xf for d in best) and \
                not any((0x0044 >> (4 * (3 - d))) & 0xf for d in live if d not in best)
            print('\nDual ISO: high gain on digit(s) %s splits the rows cleanly (high rows %s). '
                  'Needed high digits for 100/1600: 0x%04x. mlv_lite uses 0x0044: %s' % (
                      '+'.join(DIGITS[d][0] for d in best), sorted(set().union(*(rows_of[d] for d in best))), nib,
                      'MATCHES' if ok else 'WRONG, change sg_dual_nib'))
        else:
            print('\nNo digit pair splits the rows into two clean halves: Dual ISO by rows may not work '
                  'as assumed. Send this output for a look.')
    return 0


def selftest():
    """fake probe like M50 M01-0211: B drives rows % 8 in 0..3, C rows % 8 in 4..7, A and D nothing"""
    rng = np.random.default_rng(0)
    P = 16
    pats = PATTERNS * 2
    means, rows, cols = [], [], []
    for p in pats[2:] + pats[:2]:            # start mid-cycle like a real take
        for f in range(24):
            r = np.full(P, 100.0)
            ph = np.arange(P) % 8
            if p == '4444':
                r *= 16
            else:
                if p[1] == '4':
                    r[ph < 4] *= 16
                if p[2] == '4':
                    r[ph >= 4] *= 16
            r *= 1 + rng.normal(0, 0.01, P)
            rows.append(r)
            cols.append(np.full(P, r.mean()) * (1 + rng.normal(0, 0.01, P)))
            means.append(r.mean())
    return analyze(np.array(means), np.array(rows), np.array(cols), P, 24)


if __name__ == '__main__':
    sys.exit(main())
