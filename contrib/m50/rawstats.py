#!/usr/bin/env python3
"""Raw brightness of M50 MLV clips, for exposure / gain tests.

    rawstats.py CLIP.MLV [CLIP2.MLV ...] [--frame N]

Extracts one frame per clip with mlvcrx (CinemaDNG, uncompressed 16-bit), then reports,
from the centre half of the frame and per Bayer channel, the black-subtracted mean and the
99.5th percentile, plus the clipped share. With several clips it prints the difference in
stops against the first one, which is how a gain level is measured when nothing else changed.
"""
import os
import subprocess
import sys
import tempfile

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
MLVCRX = os.path.join(HERE, 'mlvcrx', 'mlvcrx')


def tags(path):
    out = subprocess.run(['exiftool', '-s', '-s', '-s', '-n', '-StripOffsets', '-ImageWidth', '-ImageHeight',
                          '-BitsPerSample', '-BlackLevel', '-WhiteLevel', path],
                         capture_output=True, text=True, check=True).stdout.split('\n')
    v = [l.strip() for l in out]
    return int(v[0].split()[0]), int(v[1]), int(v[2]), int(v[3]), float(v[4].split()[0]), float(v[5])


def frame(mlv, idx):
    d = tempfile.mkdtemp(prefix='rawstats_')
    subprocess.run([MLVCRX, mlv, '--dng', d, '--frames', str(idx + 1)], check=True,
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    dngs = sorted(f for f in os.listdir(d) if f.lower().endswith('.dng'))
    if not dngs:
        raise RuntimeError('mlvcrx wrote no DNG for ' + mlv)
    p = os.path.join(d, dngs[min(idx, len(dngs) - 1)])
    off, w, h, bps, black, white = tags(p)
    with open(p, 'rb') as f:
        f.seek(off)
        a = np.frombuffer(f.read(w * h * 2), dtype='<u2').reshape(h, w).astype(np.float64)
    for f in dngs:
        os.remove(os.path.join(d, f))
    os.rmdir(d)
    return a, black, white


def stats(mlv, idx):
    a, black, white = frame(mlv, idx)
    h, w = a.shape
    c = a[h // 4:h * 3 // 4 & ~1, w // 4:w * 3 // 4 & ~1]
    chans = {'R?': c[0::2, 0::2], 'G1': c[0::2, 1::2], 'G2': c[1::2, 0::2], 'B?': c[1::2, 1::2]}
    out = {}
    for k, v in chans.items():
        s = v - black
        out[k] = (s.mean(), np.percentile(s, 99.5))
    g = np.concatenate([chans['G1'].ravel(), chans['G2'].ravel()]) - black
    clip = float((c >= white - 64).mean() * 100)
    return out, g.mean(), clip, black, white, a.shape


def main():
    args = [a for a in sys.argv[1:] if not a.startswith('--')]
    idx = 0
    if '--frame' in sys.argv:
        idx = int(sys.argv[sys.argv.index('--frame') + 1])
    if not args:
        print(__doc__)
        return 1
    ref = None
    for mlv in args:
        ch, gmean, clip, black, white, shape = stats(mlv, idx)
        stops = '' if ref is None else '  %+.2f stops vs %s' % (np.log2(max(gmean, 1e-3) / max(ref[1], 1e-3)), ref[0])
        print('%s  %dx%d  black %d white %d  green mean %.1f  clipped %.2f%%%s' %
              (os.path.basename(mlv), shape[1], shape[0], black, white, gmean, clip, stops))
        print('    ' + '  '.join('%s mean %.1f p99.5 %.0f' % (k, m, p) for k, (m, p) in ch.items()))
        if ref is None:
            ref = (os.path.basename(mlv), gmean)
    return 0


if __name__ == '__main__':
    sys.exit(main())
