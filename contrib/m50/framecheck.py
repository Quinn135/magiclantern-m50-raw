#!/usr/bin/env python3
"""Is every frame of a clip one whole picture? (Open Gate 3x3 / Tall 5x checks)

    framecheck.py CLIP.MLV [--frames N]
    framecheck.py --selftest

For a few frames of the clip this reports:
  - repeat: does the picture start over partway down the frame (the capture held more rows
    than the sensor sent, so the next sensor frame follows: the broken Open Gate 3x3 clips),
    and at which row;
  - dark bands: rows or columns at the edges with no picture (e.g. the purple strip on the
    right of the 3x3 tests);
  - jitter: how far the picture moves up / down from one frame to the next.
Shoot something detailed and lit; a dark or flat scene can't show a repeat.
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


def green(a):
    """half-resolution plane from one green site per 2x2 (any Bayer order is fine for this)"""
    return a[0::2, 1::2].astype(np.float64)


def _hp(g):
    """detail only (minus a 9-px box blur along x and y): dark scenes and smooth gradients don't
    fake a match"""
    k = 9
    c = np.cumsum(np.pad(g, ((0, 0), (k // 2 + 1, k // 2)), mode='edge'), axis=1)
    bx = (c[:, k:] - c[:, :-k]) / k
    c = np.cumsum(np.pad(bx, ((k // 2 + 1, k // 2), (0, 0)), mode='edge'), axis=0)
    b = (c[k:] - c[:-k]) / k
    return g - b


def repeat_row(g, min_frac=0.25):
    """row (in g units) where the picture starts over further down, or None.
    Takes the most detailed band near the top (2026-12-01: M01-0129's top was a black screen, the
    plain top band found nothing) and looks for it lower down (normalized correlation of the
    detail, over x shifts)."""
    h, w = g.shape
    band = max(16, h // 12)
    m = w // 5                                    # margin: room for x shifts up to w / 5
    d = _hp(g)
    refs = []
    for y0 in range(2, max(3, int(h * 0.35)), max(4, band // 2)):
        refs.append((float(d[y0:y0 + band, m:w - m].std()), y0))
    refs.sort(reverse=True)
    found = []
    for _, y0 in refs[:3]:
        top = d[y0:y0 + band, m:w - m]
        top = (top - top.mean()) / (top.std() + 1e-9)
        best = (0.0, None, 0)
        for y in range(y0 + int(h * min_frac), h - band - 1):
            for dx in range(-160, 161, 2):
                x0, x1 = m + dx, w - m + dx
                if x0 < 0 or x1 > w:
                    continue
                b = d[y:y + band, x0:x1]
                sd = b.std()
                if sd < 1e-6:
                    continue
                c = float(np.mean(top * (b - b.mean()) / sd))
                if c > best[0]:
                    best = (c, y - y0, dx)
        if best[0] > 0.9:
            return best
        found.append(best)
    # weaker matches count when two different bands agree on the same place (the repeat is the
    # next sensor frame, so it never matches exactly: M01-0129 gave 0.65-0.69 from every band)
    for i, a in enumerate(found):
        for b in found[i + 1:]:
            if min(a[0], b[0]) > 0.5 and a[1] is not None and b[1] is not None and \
                    abs(a[1] - b[1]) <= 2 and abs(a[2] - b[2]) <= 4:
                return a if a[0] >= b[0] else b
    return None


def dark_edges(g, frac=0.08):
    """(rows at top, rows at bottom, cols at left, cols at right) that are near black"""
    level = np.percentile(g, 90)
    if level <= 0:
        return (0, 0, 0, 0)
    # empty sensor area: near black AND flat (dark hair or shadows have texture)
    thr = level * 0.03
    rows = (g.mean(axis=1) < thr) & (g.std(axis=1) < level * 0.02)
    cols = (g.mean(axis=0) < thr) & (g.std(axis=0) < level * 0.02)

    def run(v):
        n = 0
        for x in v:
            if not x:
                break
            n += 1
        return n
    return run(rows), run(rows[::-1]), run(cols), run(cols[::-1])


def black_band(g, min_rows=5):
    """(first, last) g row of a band of black, flat rows inside the frame (not at an edge), or
    None. The gap between two sensor frames looks like this (2026-12-01 Tall 5x: 17 rows at ~0
    with picture above and below, while the repeated picture was too different to correlate)."""
    level = np.percentile(g, 90)
    if level <= 0:
        return None
    # whole rows near black and flat (only noise): a dark scene has p90 near 70 DN, so allow a
    # few % of it for the noise of black rows
    rows = (g.mean(axis=1) < level * 0.03) & (g.std(axis=1) < level * 0.04)
    h = len(rows)
    y = 0
    while y < h:
        if rows[y]:
            y0 = y
            while y < h and rows[y]:
                y += 1
            if y - y0 >= min_rows and y0 > h * 0.1 and y < h * 0.98:
                return (y0, y - 1)
        y += 1
    return None


def vshift(g0, g1, maxs=12):
    """vertical shift (g rows) of g1 against g0 that matches best"""
    h, w = g0.shape
    a = g0[maxs:h - maxs, w // 8: w * 7 // 8]
    a = (a - a.mean()) / (a.std() + 1e-9)
    best = (-2.0, 0)
    for s in range(-maxs, maxs + 1):
        b = g1[maxs + s:h - maxs + s, w // 8: w * 7 // 8]
        b = (b - b.mean()) / (b.std() + 1e-9)
        c = float(np.mean(a * b))
        if c > best[0]:
            best = (c, s)
    return best[1]


def check_frames(frames):
    gs = [green(f) for f in frames]
    h = gs[0].shape[0]
    reps = [r for r in (repeat_row(g) for g in gs[:3]) if r]
    # a real repeat sits at the same row in every frame; texture look-alikes don't
    rep = None
    for r in reps:
        if sum(1 for q in reps if abs(q[1] - r[1]) <= 2) >= min(2, len(gs[:3])):
            rep = r
            break
    bands = [black_band(g) for g in gs[:3]]
    band = bands[0] if bands[0] and all(b and abs(b[0] - bands[0][0]) <= 2 for b in bands) else None
    edges = dark_edges(gs[0])
    shifts = [vshift(gs[0], g) for g in gs[1:]]
    lines = []
    if rep:
        lines.append('REPEAT: the picture starts again at row %d of %d (x shift %d px): each frame holds '
                     'more rows than the sensor sent' % (rep[1] * 2, h * 2, rep[2] * 2))
    elif band:
        lines.append('FRAME ENDS EARLY: black rows %d..%d in every frame, then the next sensor frame starts: '
                     'the sensor sent about %d rows, the capture holds %d' % (band[0] * 2, band[1] * 2 + 1, band[0] * 2, h * 2))
    else:
        lines.append('one picture per frame (no repeat found)')
    t, b, l, r = (e * 2 for e in edges)
    if any((t, b, l, r)):
        lines.append('dark edges: top %d, bottom %d, left %d, right %d px' % (t, b, l, r))
    else:
        lines.append('no dark edges')
    if shifts:
        big = max(abs(s) for s in shifts) * 2
        lines.append('jitter: frame-to-frame vertical shift %s px (%s)' % (
            ' '.join('%+d' % (s * 2) for s in shifts),
            'steady' if big <= 2 else 'MOVES (or the camera / subject moved)'))
    return rep or band, edges, shifts, lines


def main():
    if '--selftest' in sys.argv:
        return selftest()
    args = [a for a in sys.argv[1:] if not a.startswith('--')]
    if not args:
        print(__doc__)
        return 1
    n = int(sys.argv[sys.argv.index('--frames') + 1]) if '--frames' in sys.argv else 6
    import dualiso
    d = tempfile.mkdtemp(prefix='fcheck_')
    try:
        subprocess.run([MLVCRX, args[0], '--dng', d, '--frames', str(n)], check=True,
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        fs = sorted(f for f in os.listdir(d) if f.lower().endswith('.dng'))
        if not fs:
            print('no frames decoded')
            return 1
        frames = []
        for f in fs:
            a, info = dualiso.dng_read(os.path.join(d, f))
            frames.append(np.maximum(a.astype(np.float64) - info['black'], 0))
    finally:
        shutil.rmtree(d, ignore_errors=True)
    print('%s: %dx%d, %d frames checked' % (os.path.basename(args[0]), frames[0].shape[1], frames[0].shape[0], len(frames)))
    for l in check_frames(frames)[3]:
        print('  ' + l)
    return 0


def selftest():
    """a detailed fake picture: whole frames vs the broken 3x3 clips (next frame starts at row
    838 + 28, shifted 212 px, dark strip on the right, 2-row jitter)"""
    rng = np.random.default_rng(3)
    H, W = 1336, 2008
    scene = rng.random((1600, 2400)) * 1000
    scene = scene + np.add.outer(np.sin(np.arange(1600) / 9.0), np.cos(np.arange(2400) / 13.0)) * 400
    whole = [scene[10 + 2 * (i % 2):10 + 2 * (i % 2) + H, 100:100 + W] for i in range(4)]
    ok = check_frames([scene[10:10 + H, 100:100 + W]] * 3)
    print('whole frames:')
    for l in ok[3]:
        print('  ' + l)
    broken = []
    for i in range(4):
        f = np.zeros((H, W))
        top = scene[10 + 2 * (i % 2):10 + 2 * (i % 2) + 838, 100:100 + W]
        f[:838] = top
        f[866:] = np.roll(scene[10:10 + H - 866, 100:100 + W], -212, axis=1)
        f[:, W - 208:] = 0
        broken.append(f)
    bad = check_frames(broken)
    print('broken 3x3-style frames:')
    for l in bad[3]:
        print('  ' + l)
    # Tall 5x style: picture, ~17 black rows, a different-looking next frame
    tall = []
    for i in range(3):
        f = scene[200:200 + H, 100:100 + W].copy()
        f[1170:1204] = 0.5
        f[1204:] = rng.random((H - 1204, W)) * 300
        tall.append(f)
    tb = check_frames(tall)
    print('tall 5x-style frames:')
    for l in tb[3]:
        print('  ' + l)
    good = tb[0] is not None and ok[0] is None and bad[0] is not None and abs(bad[0][1] * 2 - 866) <= 8 and bad[1][3] * 2 >= 200
    print('selftest %s' % ('OK' if good else 'FAILED'))
    return 0 if good else 1


if __name__ == '__main__':
    sys.exit(main())
