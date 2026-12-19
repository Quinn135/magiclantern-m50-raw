#!/usr/bin/env python3
"""Night stack: many frames of one clip -> one clean raw photo (DNG).

    stack.py CLIP.MLV [OUT.DNG] [--frames N] [--first K] [--no-align] [--keep-motion]
    stack.py --selftest

Record a few seconds of a still scene (tripod is best; handheld works for small shakes), then
this averages up to N frames (default 48) into one DNG. Noise drops by about the square root of
the number of frames: 16 frames = 4x less noise (2 stops), 48 = ~7x. The output keeps the raw
data (16-bit, so the extra precision is kept) and opens in any raw editor like a photo.

- Alignment: each frame is matched to the first by phase correlation on the green plane and
  moved in whole 2-pixel steps, so the colour pattern stays intact. Frames that don't match
  (big movement, blur) are left out.
- Moving things (people, cars, leaves) are removed by default: per pixel, values far from the
  median of all frames are dropped before averaging. --keep-motion averages everything instead
  (motion blur / light trails).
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
    return a[0::2, 1::2].astype(np.float64)


def shift_of(ref_f, g):
    """(dy, dx, peak) in green-plane pixels that moves g onto the reference (ref_f = conj FFT)"""
    h, w = g.shape
    win = np.outer(np.hanning(h), np.hanning(w))
    G = np.fft.rfft2((g - g.mean()) * win)
    r = ref_f * G
    r /= np.abs(r) + 1e-9
    c = np.fft.irfft2(r, s=(h, w))
    i = int(np.argmax(c))
    dy, dx = divmod(i, w)
    if dy > h // 2:
        dy -= h
    if dx > w // 2:
        dx -= w
    # peak height in standard deviations of the correlation surface: a real match stands out
    # by tens to hundreds, pure noise by about 5
    peak = float((c.flat[i] - c.mean()) / (c.std() + 1e-12))
    return -dy, -dx, peak


def ref_fft(g):
    h, w = g.shape
    win = np.outer(np.hanning(h), np.hanning(w))
    return np.conj(np.fft.rfft2((g - g.mean()) * win))


def move(a, dy, dx):
    """shift a full Bayer frame by (2*dy, 2*dx); uncovered edges are NaN"""
    out = np.full(a.shape, np.nan)
    h, w = a.shape
    sy, sx = 2 * dy, 2 * dx
    ys0, ys1 = max(0, -sy), min(h, h - sy)
    xs0, xs1 = max(0, -sx), min(w, w - sx)
    out[ys0 + sy:ys1 + sy, xs0 + sx:xs1 + sx] = a[ys0:ys1, xs0:xs1]
    return out


def noise_level(a):
    """robust pixel-noise estimate (DN) from a full Bayer frame: same-colour neighbour differences"""
    g = green(a)
    d = (g[:, 1:] - g[:, :-1]).ravel()
    d = d[np.isfinite(d)]
    return float(1.4826 * np.median(np.abs(d - np.median(d))) / np.sqrt(2))


def tiles(g, n=3):
    h, w = g.shape
    th, tw = h // n, w // n
    return [g[i * th:(i + 1) * th, j * tw:(j + 1) * tw] for i in range(n) for j in range(n)]


def tile_shift(refs, g, min_peak):
    """shift most of a 3x3 grid of tiles agree on, within 1 px (one moving object can't win;
    a slightly rotated handheld frame gives tiles a pixel apart), or None"""
    found = []
    for rf, t in zip(refs, tiles(g)):
        dy, dx, pk = shift_of(rf, t)
        if pk >= min_peak:
            found.append((dy, dx, pk))
    if not found:
        return None, 0.0
    best, members = None, []
    for dy, dx, _ in found:
        m = [f for f in found if abs(f[0] - dy) <= 1 and abs(f[1] - dx) <= 1]
        if len(m) > len(members) or (len(m) == len(members) and sum(f[2] for f in m) > sum(f[2] for f in members)):
            best, members = (dy, dx), m
    if len(members) < 3:
        return None, max(f[2] for f in found)
    w = np.array([f[2] for f in members])
    dy = int(round(np.sum(w * [f[0] for f in members]) / w.sum()))
    dx = int(round(np.sum(w * [f[1] for f in members]) / w.sum()))
    return (dy, dx), max(w)


def stack(frames, black, align=True, reject=True, min_peak=10.0, log=print):
    """frames: list of HxW float arrays (raw DN). -> (stacked HxW, used count, shifts)"""
    ref = frames[0]
    refs = [ref_fft(t) for t in tiles(green(ref))] if align else None
    moved, shifts, out_ = [], [], []
    for i, f in enumerate(frames):
        if align and i:
            sh, pk = tile_shift(refs, green(f), min_peak)
            if sh is None:
                out_.append(i)
                continue
            dy, dx = sh
            f = move(f, dy, dx)
            shifts.append((dy * 2, dx * 2))
        else:
            shifts.append((0, 0))
        moved.append(f)
    if out_:
        log('  %d frame(s) left out, no match (camera or scene moved too much): %s' % (
            len(out_), ' '.join(str(i) for i in out_[:20]) + (' ...' if len(out_) > 20 else '')))
    s = np.array(moved)
    if reject and len(moved) >= 5:
        med = np.nanmedian(s, axis=0)
        mad = np.nanmedian(np.abs(s - med), axis=0) * 1.4826
        # noise floor: read noise of one frame, plus shot noise of the level
        floor = np.maximum(noise_level(frames[0]), 1.0) + np.sqrt(np.maximum(med - black, 0) * 0.3)
        sig = np.maximum(mad, floor)
        s = np.where(np.abs(s - med) <= 4 * sig, s, np.nan)
    out = np.nanmean(s, axis=0)
    # edges nobody covered: first frame
    bad = ~np.isfinite(out)
    out[bad] = frames[0][bad]
    return out, len(moved), shifts


def decode(path, first, n):
    import dualiso
    d = tempfile.mkdtemp(prefix='stack_')
    try:
        cmd = [MLVCRX, path, '--dng', d, '--frames', str(first + n)]
        subprocess.run(cmd, check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        fs = sorted(x for x in os.listdir(d) if x.lower().endswith('.dng'))[first:first + n]
        if not fs:
            raise SystemExit('no frames decoded from ' + path)
        frames, info = [], None
        for f in fs:
            a, inf = dualiso.dng_read(os.path.join(d, f))
            if info is None:
                info = inf
            frames.append(a.astype(np.float64))
    finally:
        shutil.rmtree(d, ignore_errors=True)
    return frames, info


def write(out, info, s, black, white):
    """16-bit output keeping the black level: scale the signal up to use the full range"""
    import dualiso
    k = (65535.0 - black) / (white - black)
    a = np.clip(black + (s - black) * k, 0, 65535)
    dualiso.dng_write(out, info, np.round(a), black + (white - black) * k)
    return k


def main():
    if '--selftest' in sys.argv:
        return selftest()
    argv = sys.argv[1:]
    opt = {'--frames', '--first'}
    args = [a for i, a in enumerate(argv) if not a.startswith('--') and (i == 0 or argv[i - 1] not in opt)]
    if not args:
        print(__doc__)
        return 1
    n = int(argv[argv.index('--frames') + 1]) if '--frames' in argv else 48
    first = int(argv[argv.index('--first') + 1]) if '--first' in argv else 0
    src = args[0]
    out = args[1] if len(args) > 1 else os.path.splitext(os.path.basename(src))[0] + '_stack%d.dng' % n
    frames, info = decode(src, first, n)
    black, white = info['black'], info['white']
    print('%s: %d frames, %dx%d, black %d white %d' % (os.path.basename(src), len(frames),
          info['w'], info['h'], black, white))
    s, used, shifts = stack(frames, black, align='--no-align' not in argv, reject='--keep-motion' not in argv)
    mv = max((max(abs(a), abs(b)) for a, b in shifts), default=0)
    print('  stacked %d frames (largest shift %d px)' % (used, mv))
    n0, n1 = noise_level(frames[0]), noise_level(s)
    print('  pixel noise %.1f -> %.1f DN: %.1fx less (ideal %.1fx for %d frames)' % (
          n0, n1, n0 / max(n1, 1e-6), np.sqrt(used), used))
    k = write(out, info, s, black, white)
    print('  wrote %s (16-bit, values x%.2f)' % (out, k))
    return 0


def selftest():
    """a fake scene with shot + read noise, handheld shifts and a moving square"""
    rng = np.random.default_rng(5)
    H, W, black, white = 400, 600, 2048.0, 16383.0
    yy, xx = np.mgrid[0:H + 40, 0:W + 40]
    scene = 300 + 2500 * (0.5 + 0.5 * np.sin(xx / 17.0) * np.cos(yy / 23.0)) + 800 * ((xx // 40 + yy // 40) % 2)
    frames, truth = [], scene[20:20 + H, 20:20 + W]
    sh = [(0, 0)] + [(2 * rng.integers(-4, 5), 2 * rng.integers(-4, 5)) for _ in range(23)]
    for i, (dy, dx) in enumerate(sh):
        sig = scene[20 + dy:20 + dy + H, 20 + dx:20 + dx + W].copy()
        if i % 3 == 1:                                       # something passes through
            sig[100:160, 50 + 10 * i:110 + 10 * i] = 9000
        e = rng.poisson(sig * 0.5) / 0.5 + rng.normal(0, 6, sig.shape)
        frames.append(black + e)
    s, used, shifts = stack(frames, black, log=lambda *a: None)
    ok_align = used == len(sh) and all(shifts[i] == tuple(int(v) for v in sh[i]) for i in range(len(sh)))
    inner = (slice(40, H - 40), slice(40, W - 40))
    err1 = np.std((frames[0] - black - truth)[inner])
    errs = np.std((s - black - truth)[inner])
    ghost = np.max(np.abs(s - black - truth)[100:160, 60:400])
    print('alignment %s, noise %.1f -> %.1f DN (%.1fx, ideal %.1fx), moving square residue %.0f DN' % (
          'exact' if ok_align else 'WRONG', err1, errs, err1 / errs, np.sqrt(used), ghost))
    good = ok_align and err1 / errs > 0.7 * np.sqrt(used) and ghost < 200
    print('selftest %s' % ('OK' if good else 'FAILED'))
    return 0 if good else 1


if __name__ == '__main__':
    sys.exit(main())
