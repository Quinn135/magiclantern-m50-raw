#!/usr/bin/env python3
"""Photon transfer from a static clip: how much a readout bins (averages) pixels.

    ptc.py CLIP.MLV [CLIP2.MLV ...] [--frames N]

Point the camera at a still, evenly lit, slightly defocused scene with a range of brightness
(a wall with a lamp), tripod, 2-3 s per clip, same ISO for every clip. For each clip this takes
the per-pixel variance over time (scene texture cancels out) against the mean, in 14-bit units,
on one green plane, and fits variance = slope * mean + read_noise^2. Shot noise makes the slope
the gain in DN per electron. Averaging N sensor pixels into one divides the slope by N, so with
a 1:1 clip (5x) as the reference:
    slope(1:1) / slope(readout) = how many sensor pixels each output pixel averages
e.g. 3 = three columns binned, rows skipped; 9 = 3x3 binned; 1 = pure skipping.
"""
import os
import shutil
import subprocess
import sys
import tempfile

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
MLVCRX = os.path.join(HERE, 'mlvcrx', 'mlvcrx')


def frames_of(path, n):
    import dualiso
    d = tempfile.mkdtemp(prefix='ptc_')
    try:
        subprocess.run([MLVCRX, path, '--dng', d, '--frames', str(n)], check=True,
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        out = []
        info = None
        for f in sorted(x for x in os.listdir(d) if x.lower().endswith('.dng')):
            a, info = dualiso.dng_read(os.path.join(d, f))
            out.append(a[0::2, 1::2].astype(np.float64))
    finally:
        shutil.rmtree(d, ignore_errors=True)
    return np.array(out), info


def ptc(stack, black, white):
    """-> (slope, read noise, points) in 14-bit DN"""
    scale = 16383.0 / white                      # 10 / 12-bit clips to 14-bit units
    s = (stack - black) * scale
    ws = (white - black) * scale
    # lights flicker: every frame a little brighter or darker as a whole. Scale each frame to the
    # average brightness first, so only pixel noise is left over time.
    fm = np.array([np.median(f[f > ws * 0.02]) if (f > ws * 0.02).sum() > 1000 else 1.0 for f in s])
    s = s * (fm.mean() / np.maximum(fm, 1e-6))[:, None, None]
    mean = s.mean(axis=0)
    var = s.var(axis=0, ddof=1)
    ok = (mean > 0) & (mean < ws * 0.8)
    m, v = mean[ok], var[ok]
    # binned medians along the mean (robust to the odd moving pixel)
    edges = np.quantile(m, np.linspace(0.02, 0.98, 25))
    pts = []
    for lo, hi in zip(edges[:-1], edges[1:]):
        sel = (m >= lo) & (m < hi)
        if sel.sum() > 200:
            pts.append((float(np.median(m[sel])), float(np.median(v[sel]))))
    if len(pts) < 4:
        return None
    x = np.array([p[0] for p in pts])
    y = np.array([p[1] for p in pts])
    k, c = np.polyfit(x, y, 1)
    return k, float(np.sqrt(max(c, 0))), pts


def main():
    argv = sys.argv[1:]
    args = [a for i, a in enumerate(argv) if not a.startswith('--') and (i == 0 or argv[i - 1] != '--frames')]
    if not args:
        print(__doc__)
        return 1
    n = int(sys.argv[sys.argv.index('--frames') + 1]) if '--frames' in sys.argv else 24
    res = []
    for p in args:
        stack, info = frames_of(p, n)
        if len(stack) < 4:
            print('%s: too few frames' % p)
            continue
        r = ptc(stack, info['black'], info['white'])
        if not r:
            print('%s: not enough tonal range' % p)
            continue
        k, rn, pts = r
        res.append((os.path.basename(p), k, rn, stack.shape))
        print('%s: %d frames %dx%d (green plane), slope %.3f DN/e, read noise %.1f DN (14-bit units), %.0f..%.0f DN' %
              (os.path.basename(p), len(stack), stack.shape[2], stack.shape[1], k, rn, pts[0][0], pts[-1][0]))
        if '--points' in sys.argv:
            for mx, vy in pts:
                print('    mean %8.1f  var %10.1f  var/mean %.3f' % (mx, vy, vy / max(mx, 1e-6)))
    if len(res) >= 2:
        ref = max(res, key=lambda r: r[1])          # highest slope = least averaging (1:1)
        print('\nrelative to %s (highest slope, taken as 1:1):' % ref[0])
        for name, k, rn, sh in res:
            print('  %-20s averages ~%.1f sensor pixels per output pixel' % (name, ref[1] / k))
    return 0


if __name__ == '__main__':
    sys.exit(main())
