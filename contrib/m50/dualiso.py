#!/usr/bin/env python3
"""Merge M50 Dual ISO frames (mlv_lite "Sensor gain: Dual ISO ...") into normal HDR DNGs.

    dualiso.py CLIP.MLV OUTDIR [--frames N]     convert a clip (needs mlvcrx) and merge
    dualiso.py DNGDIR [--inplace|OUTDIR]        merge DNGs that mlvcrx already wrote
    dualiso.py --preview DNGDIR OUT.mp4 [--fps 23.976]  quick tone-mapped preview of merged DNGs
    dualiso.py --check DNG                      exit 0 if the frame is Dual ISO (prints the pattern)
    dualiso.py --selftest DNG                   synthetic Dual ISO frame in that DNG: merge, compare

In a Dual ISO frame some sensor rows were read at a low gain (keeps the highlights) and the
others at a high gain (clean shadows). This tool
  1. finds which rows are which: per row-phase brightness over a period of 2..16 rows,
  2. measures the gain ratio between them from unclipped mid-tones of the same colour,
  3. fills each half's missing rows from the nearest rows of the same colour and class,
  4. blends: the high-gain rows' signal where it is not near clipping, the low-gain rows'
     (scaled up) in the highlights, with a smooth crossover,
and writes a 16-bit DNG with the new white level. The result has the low ISO's highlights
and close to the high ISO's shadow noise; in the highlights the vertical resolution halves.
"""
import os
import shutil
import struct
import subprocess
import sys
import tempfile

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
MLVCRX = os.path.join(HERE, 'mlvcrx', 'mlvcrx')


# ---------------------------------------------------------------- DNG in / out (mlvcrx DNGs)
def _ifd_tags(buf, off, bo):
    n = struct.unpack_from(bo + 'H', buf, off)[0]
    tags = {}
    for i in range(n):
        e = off + 2 + i * 12
        tag, typ, cnt = struct.unpack_from(bo + 'HHI', buf, e)
        tags[tag] = (typ, cnt, e + 8)
    nxt = struct.unpack_from(bo + 'I', buf, off + 2 + n * 12)[0]
    return tags, nxt


def _val(buf, bo, t):
    typ, cnt, p = t
    if typ == 3:
        return struct.unpack_from(bo + 'H', buf, p)[0]
    if typ == 4:
        if cnt == 1:
            return struct.unpack_from(bo + 'I', buf, p)[0]
        q = struct.unpack_from(bo + 'I', buf, p)[0]
        return struct.unpack_from(bo + 'I', buf, q)[0]
    if typ == 5:
        q = struct.unpack_from(bo + 'I', buf, p)[0]
        a, b = struct.unpack_from(bo + 'II', buf, q)
        return a / b
    raise ValueError('tag type %d' % typ)


def dng_read(path):
    """-> (array uint16 HxW, info dict with black, white and where to patch)"""
    buf = bytearray(open(path, 'rb').read())
    bo = '<' if buf[:2] == b'II' else '>'
    ifd = struct.unpack_from(bo + 'I', buf, 4)[0]
    found = None
    seen = 0
    while ifd and seen < 8:
        tags, nxt = _ifd_tags(buf, ifd, bo)
        if 273 in tags and 50717 in tags:
            found = tags
            break
        if 330 in tags:   # SubIFDs
            typ, cnt, p = tags[330]
            ifd = struct.unpack_from(bo + 'I', buf, p)[0]
        else:
            ifd = nxt
        seen += 1
    if not found:
        raise RuntimeError('no raw IFD in ' + path)
    w, h = _val(buf, bo, found[256]), _val(buf, bo, found[257])
    bps = _val(buf, bo, found[258])
    if bps != 16:
        raise RuntimeError('%s: %d bits per sample, need 16 (mlvcrx DNGs are 16)' % (path, bps))
    off = _val(buf, bo, found[273])
    black = float(_val(buf, bo, found[50714]))
    white = float(_val(buf, bo, found[50717]))
    a = np.frombuffer(bytes(buf[off:off + w * h * 2]), dtype=bo + 'u2').reshape(h, w).copy()
    return a, dict(buf=buf, bo=bo, off=off, black=black, white=white, tags=found, w=w, h=h)


def dng_write(path, info, a, white):
    buf = info['buf']
    bo = info['bo']
    off = info['off']
    buf[off:off + a.size * 2] = a.astype(bo + 'u2').tobytes()
    typ, cnt, p = info['tags'][50717]
    if typ == 3:
        struct.pack_into(bo + 'H', buf, p, int(white))
    elif typ == 4 and cnt == 1:
        struct.pack_into(bo + 'I', buf, p, int(white))
    else:
        raise RuntimeError('WhiteLevel tag layout not supported')
    open(path, 'wb').write(bytes(buf))


# ---------------------------------------------------------------- Dual ISO analysis / merge
def row_classes(s, white_s, periods=(2, 4, 8, 16)):
    """s: black-subtracted frame. -> (period, bool mask of high-gain row phases) or None"""
    h, w = s.shape
    c = s[h // 8:h * 7 // 8, w // 8:w * 7 // 8]
    c = c[:c.shape[0] // 16 * 16]
    rows = np.median(np.minimum(c, white_s * 0.9), axis=1)
    best = None
    for P in periods:
        ph = np.array([np.median(rows[k::P]) for k in range(P)])
        ph = np.maximum(ph, 1e-3)
        lo, hi = ph.min(), ph.max()
        if hi / lo < 1.6:
            continue
        mask = ph > np.sqrt(lo * hi)
        # both classes must contain both Bayer row colours
        ks = np.arange(P)
        if P % 2 or not (mask & (ks % 2 == 0)).any() or not (mask & (ks % 2 == 1)).any() \
                or not (~mask & (ks % 2 == 0)).any() or not (~mask & (ks % 2 == 1)).any():
            continue
        score = np.log2(ph[mask].min() / ph[~mask].max())
        if best is None or score > best[2] + 0.2:
            best = (P, mask, score)
    if best is None or best[2] < 0.5:
        return None
    return best[0], best[1]


def fill_rows(s, have):
    """values for every row from the nearest rows (same Bayer row colour) where have[y]"""
    h = s.shape[0]
    out = np.empty_like(s)
    ys = np.arange(h)
    for col in (0, 1):
        src = np.nonzero(have & (ys % 2 == col))[0]
        dst = ys[ys % 2 == col]
        if len(src) == 0:
            out[dst] = 0
            continue
        # linear interpolation between the nearest source rows above and below
        j = np.searchsorted(src, dst)
        j0 = np.clip(j - 1, 0, len(src) - 1)
        j1 = np.clip(j, 0, len(src) - 1)
        y0, y1 = src[j0], src[j1]
        t = np.where(y1 != y0, (dst - y0) / np.maximum(y1 - y0, 1), 0.0)
        out[dst] = s[y0] * (1 - t)[:, None] + s[y1] * t[:, None]
        exact = np.isin(dst, src)
        out[dst[exact]] = s[dst[exact]]
    return out


def gain_ratio(s, hi_rows, white_s):
    """ratio high/low from same-colour neighbouring rows, mid-tones only"""
    H = fill_rows(s, hi_rows)
    L = fill_rows(s, ~hi_rows)
    ok = (H > white_s * 0.05) & (H < white_s * 0.8) & (L > 4)
    if ok.sum() < 500:
        return None
    r = H[ok] / L[ok]
    return float(np.median(r))


def low_noise(s, hi_rows, white_s):
    """read noise of the low-gain rows (DN), from same-colour low rows 2 apart in dark areas"""
    ys = np.nonzero(~hi_rows)[0]
    ys = ys[(ys + 2 < s.shape[0])]
    ys = ys[~hi_rows[ys + 2]]
    if len(ys) < 8:
        return 4.0
    d = s[ys + 2] - s[ys]
    dark = (s[ys] < white_s * 0.01) & (s[ys] > -white_s * 0.01)
    if dark.sum() < 1000:
        return 4.0
    mad = np.median(np.abs(d[dark] - np.median(d[dark])))
    return max(0.5, 1.4826 * mad / np.sqrt(2))


def merge(s, hi_rows, k, white_s, noise_lo=None, fullres=True):
    """-> merged frame in high-gain units.
    fullres (2026-12-01): on low-gain rows keep the row's own sample (full vertical detail)
    wherever it is well above the low-gain read noise; the interpolated high-gain value is used
    only where read noise dominates (deep shadows). The M50's pattern is 4 + 4 rows, so
    interpolating everywhere halved the vertical detail of the whole picture."""
    H = fill_rows(s, hi_rows)                 # high gain everywhere
    L = fill_rows(s, ~hi_rows) * k            # low gain everywhere, scaled up
    # blend weight for H: 1 well below clip, 0 near it (judged on H itself and its neighbours)
    lim0, lim1 = white_s * 0.70, white_s * 0.92
    wH = np.clip((lim1 - H) / (lim1 - lim0), 0, 1)
    # native rows: keep the native sample where it is the better one
    native = hi_rows[:, None]
    out = np.where(native, wH * s + (1 - wH) * L, 0.0)
    if fullres:
        rn = low_noise(s, hi_rows, white_s) if noise_lo is None else noise_lo
        # own-sample weight: 0 at 4x read noise, 1 at 16x (log scale), low units
        snr = np.maximum(s, 1e-3) / rn
        wN = np.clip(np.log2(snr / 4.0) / 2.0, 0, 1)
        lowrow = wN * s * k + (1 - wN) * (wH * H + (1 - wH) * s * k)
    else:
        lowrow = wH * H + (1 - wH) * s * k
    out = np.where(native, out, lowrow)
    return out


def process_array(a, black, white, verbose=True):
    s = a.astype(np.float64) - black
    white_s = white - black
    cls = row_classes(s, white_s)
    if cls is None:
        return None, 'no Dual ISO row pattern found (normal frame?)'
    P, mask = cls
    hi_rows = mask[np.arange(a.shape[0]) % P]
    k = gain_ratio(s, hi_rows, white_s)
    if not k or k < 1.5:
        return None, 'gain ratio not measurable'
    m = merge(s, hi_rows, k, white_s)
    # fit (white_s * k) into 16 bits above black
    scale = min(1.0, (65535 - black) / (white_s * k))
    o = np.clip(m * scale + black, 0, 65535)
    new_white = min(65535, int(black + white_s * k * scale))
    msg = 'period %d, high-gain rows %s, ratio %.2f (%.2f stops), white %d -> %d' % (
        P, ''.join('H' if x else 'L' for x in mask), k, np.log2(k), int(white), new_white)
    return (o.astype(np.uint16), new_white), msg


def process_dng(src, dst):
    a, info = dng_read(src)
    res, msg = process_array(a, info['black'], info['white'])
    if res is None:
        if src != dst:
            shutil.copyfile(src, dst)
        return False, msg
    o, nw = res
    dng_write(dst, info, o, nw)
    return True, msg


def selftest(path, stops=3.0):
    """smooth synthetic scene (so row interpolation adds no detail error), 14-bit-like levels;
    also round-trips the merged frame through the given DNG"""
    a, info = dng_read(path)
    black, white = info['black'], info['white']
    ws = white - black
    h, w = a.shape
    rng = np.random.default_rng(1)
    k = 2 ** stops
    yy, xx = np.mgrid[0:h, 0:w]
    # horizontal exposure ramp over 12 stops, in high-gain units: from 2 DN to ws * k * 4
    truth = 2.0 * (ws * k * 2) ** (xx / (w - 1)) * (1 + 0.1 * np.sin(yy / 37.0))
    # fine vertical detail (period 6 rows: finer than the 4+4 row groups)
    truth = truth * (1 + 0.15 * np.sin(yy * 2 * np.pi / 6.0))
    hi_rows = (np.arange(h) % 8) >= 4            # M50: 4 rows per gain (probe M01-0211)
    noise = 6.0                                    # read noise, DN
    def shot(x):
        return x + rng.normal(0, 1, x.shape) * np.sqrt(noise ** 2 + np.maximum(x, 0) * 0.2)
    fake = np.where(hi_rows[:, None], shot(truth), shot(truth / k))
    fake = np.clip(fake, 0, ws)
    res, msg = process_array((fake + black).astype(np.uint16), black, white)
    print('selftest:', msg)
    if res is None:
        return 1
    o, nw = res
    tmp = tempfile.mkdtemp(prefix='disotest_')
    p = os.path.join(tmp, 't.dng')
    dng_write(p, info, o, nw)
    o2, info2 = dng_read(p)
    shutil.rmtree(tmp, ignore_errors=True)
    print('  DNG round trip: data %s, white %d' % ('same' if np.array_equal(o, o2) else 'DIFFERENT', info2['white']))
    scale = (nw - black) / (ws * k)
    rec = (o.astype(np.float64) - black) / scale
    t = np.minimum(truth, ws * k)
    lo_only = np.clip(shot(truth / k), 0, ws) * k
    hi_only = np.clip(shot(truth), 0, ws)
    for name, m in (('deep shadows (< 1% of low-ISO clip)', t < ws * k * 0.01),
                    ('mid-tones', (t > ws * 0.2) & (t < ws * 0.6)),
                    ('highlights (above high-ISO clip)', (t > ws * 1.1) & (t < ws * k * 0.9))):
        e = lambda r: np.sqrt(np.mean((r[m] - t[m]) ** 2))
        print('  %-38s merged %8.1f   low ISO alone %8.1f   high ISO alone %8.1f  (RMS error, DN)' %
              (name, e(rec), e(lo_only), e(hi_only)))
    # full-res merge vs the old one (interpolated high-gain value on every low row)
    s_fake = fake.astype(np.float64)
    m_old = merge(s_fake, hi_rows, k, ws, fullres=False)
    m_new = merge(s_fake, hi_rows, k, ws)
    mid = (t > ws * 0.2) & (t < ws * 0.6)
    print('  mid-tones with fine detail: full-res merge %.1f vs interpolating merge %.1f (RMS error, DN)' % (
        np.sqrt(np.mean((m_new[mid] - t[mid]) ** 2)), np.sqrt(np.mean((m_old[mid] - t[mid]) ** 2))))
    full = np.log2(ws * k / noise)
    print('  dynamic range (clip / read noise): low ISO %.1f stops, merged ~%.1f stops' %
          (np.log2(ws / noise), full))
    return 0


def preview(indir, out, fps=23.976):
    """half-res superpixel (RGGB assumed, like mlvcrx), grey-world WB from the first frame,
    global tone curve that keeps the merged highlights visible, H.264 via ffmpeg"""
    dngs = sorted(f for f in os.listdir(indir) if f.lower().endswith('.dng'))
    if not dngs:
        print('no DNGs in', indir)
        return 1
    proc = None
    wb = None
    for f in dngs:
        a, info = dng_read(os.path.join(indir, f))
        x = np.maximum(a.astype(np.float32) - info['black'], 0) / (info['white'] - info['black'])
        h, w = x.shape
        x = x[:h // 2 * 2, :w // 2 * 2]
        R, G1, G2, B = x[0::2, 0::2], x[0::2, 1::2], x[1::2, 0::2], x[1::2, 1::2]
        G = (G1 + G2) * 0.5
        if wb is None:
            ok = (R < 0.9) & (G < 0.9) & (B < 0.9)
            wb = (G[ok].mean() / max(R[ok].mean(), 1e-6), G[ok].mean() / max(B[ok].mean(), 1e-6))
            mid = np.median(G[ok]) if ok.any() else 0.05
            expo = 0.18 / max(mid, 1e-6)
        rgb = np.stack([R * wb[0], G, B * wb[1]], axis=-1) * expo
        rgb = rgb / (1 + rgb / 4.0)                      # soft shoulder: 4x middle grey -> 0.5
        rgb = np.where(rgb <= 0.0031308, 12.92 * rgb, 1.055 * np.power(np.maximum(rgb, 0), 1 / 2.4) - 0.055)
        img = (np.clip(rgb, 0, 1) * 255 + 0.5).astype(np.uint8)
        hh, ww = img.shape[0] // 2 * 2, img.shape[1] // 2 * 2
        img = np.ascontiguousarray(img[:hh, :ww])
        if proc is None:
            proc = subprocess.Popen(['ffmpeg', '-loglevel', 'error', '-y', '-f', 'rawvideo', '-pix_fmt', 'rgb24',
                                     '-s', '%dx%d' % (ww, hh), '-r', str(fps), '-i', '-', '-c:v', 'libx264',
                                     '-preset', 'veryfast', '-crf', '20', '-pix_fmt', 'yuv420p',
                                     '-movflags', '+faststart', out], stdin=subprocess.PIPE)
        proc.stdin.write(img.tobytes())
    proc.stdin.close()
    proc.wait()
    print('%d frames -> %s' % (len(dngs), out))
    return proc.returncode


def main():
    av = sys.argv[1:]
    if not av or av[0] in ('-h', '--help'):
        print(__doc__)
        return 1
    if av[0] == '--selftest':
        return selftest(av[1])
    if av[0] == '--preview':
        fps = float(av[av.index('--fps') + 1]) if '--fps' in av else 23.976
        return preview(av[1], av[2], fps)
    if av[0] == '--check':
        a, info = dng_read(av[1])
        res, msg = process_array(a, info['black'], info['white'])
        print(msg)
        return 0 if res is not None else 1
    src = av[0]
    nframes = int(av[av.index('--frames') + 1]) if '--frames' in av else 0
    rest = [x for i, x in enumerate(av[1:]) if not x.startswith('--') and av[i] != '--frames']
    tmp = None
    if os.path.isfile(src) and src.lower().endswith('.mlv'):
        if not rest:
            print('give an output folder')
            return 1
        tmp = tempfile.mkdtemp(prefix='diso_')
        cmd = [MLVCRX, src, '--dng', tmp]
        if nframes:
            cmd += ['--frames', str(nframes)]
        subprocess.run(cmd, check=True, stdout=subprocess.DEVNULL)
        indir, outdir = tmp, rest[0]
    else:
        indir = src
        outdir = src if '--inplace' in av else (rest[0] if rest else None)
        if not outdir:
            print('give an output folder or --inplace')
            return 1
    os.makedirs(outdir, exist_ok=True)
    dngs = sorted(f for f in os.listdir(indir) if f.lower().endswith('.dng'))
    n_ok = 0
    last = ''
    for i, f in enumerate(dngs):
        ok, msg = process_dng(os.path.join(indir, f), os.path.join(outdir, f))
        n_ok += ok
        if msg != last or i == len(dngs) - 1:
            print('%s: %s' % (f, msg))
            last = msg
    print('%d of %d frames merged -> %s' % (n_ok, len(dngs), outdir))
    if tmp:
        shutil.rmtree(tmp, ignore_errors=True)
    return 0 if n_ok else 2


if __name__ == '__main__':
    sys.exit(main())
