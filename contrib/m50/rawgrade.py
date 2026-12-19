#!/usr/bin/env python3
"""Colour-graded video straight from the raw: uncompressed M50 MLV (mlvcrx output) -> MP4.

    rawgrade.py CLIP.MLV OUT.mp4 [--look natural|graded] [--width 1920] [--crf 18] [--ev 0] [--wb auto|r,g,b] [--frames N]
    rawgrade.py CLIP.MLV --still N OUT.png [same options]      one frame, to tune the look

Pipeline (float32, linear until the tone curve):
  12/14-bit unpack -> black/white from RAWI -> white balance (one for the whole clip) ->
  Malvar-He-Cutler demosaic (full resolution) -> camera -> sRGB (Adobe matrix for the EOS M50, the
  one mlvcrx writes into its DNGs) -> exposure -> filmic shoulder/toe curve -> saturation -> sRGB
  gamma -> scale -> ffmpeg (x264, yuv420p).
Auto white balance: grey-world on mid-tone pixels that are not strongly coloured, from frames spread
over the clip. Auto exposure: the median of the clip's luminance goes to ~18 % grey, the 99.5th
percentile stays under the shoulder.
"""
import argparse, os, struct, subprocess, sys
import numpy as np
from multiprocessing import Pool
from scipy.ndimage import convolve

CM_XYZ_TO_CAM = np.array([8532, -701, -1167, -4095, 11879, 2508, -797, 2424, 7010], np.float64).reshape(3, 3) / 10000
SRGB_TO_XYZ = np.array([[0.4124564, 0.3575761, 0.1804375],
                        [0.2126729, 0.7151522, 0.0721750],
                        [0.0193339, 0.1191920, 0.9503041]])


def cam_to_srgb():
    """dcraw style: rows of (XYZ->cam . sRGB->XYZ) normalised so camera white = sRGB white"""
    cam_rgb = CM_XYZ_TO_CAM @ SRGB_TO_XYZ
    cam_rgb /= cam_rgb.sum(1, keepdims=True)
    return np.linalg.inv(cam_rgb).astype(np.float32)


def scan(path):
    """-> (w, h, bpp, black, white, [file offsets of frame data])"""
    w = h = bpp = black = white = 0
    offs = []
    with open(path, 'rb') as f:
        while True:
            hd = f.read(16)
            if len(hd) < 16:
                break
            t, sz = hd[:4], struct.unpack('<I', hd[4:8])[0]
            if sz < 16:
                break
            if t == b'RAWI':
                b = f.read(sz - 16)
                w, h = struct.unpack('<HH', b[:4])
                v = struct.unpack('<9i', b[4:40])
                bpp, black, white = v[6], v[7], v[8]
                continue
            if t == b'VIDF':
                b = f.read(16)
                space = struct.unpack('<I', b[12:16])[0]
                offs.append(f.tell() + space)
                f.seek(sz - 32, 1)
                continue
            f.seek(sz - 16, 1)
    return w, h, bpp, black, white, offs


def unpack(buf, w, h, bpp):
    """ML packing: an MSB-first bit stream over little-endian 16-bit words"""
    be = np.frombuffer(buf, '<u2').byteswap().view(np.uint8)
    if bpp == 12:
        b = be.reshape(-1, 3).astype(np.uint16)
        out = np.empty((b.shape[0], 2), np.uint16)
        out[:, 0] = (b[:, 0] << 4) | (b[:, 1] >> 4)
        out[:, 1] = ((b[:, 1] & 15) << 8) | b[:, 2]
        return out.reshape(h, w)
    bits = np.unpackbits(be)[:w * h * bpp].reshape(-1, bpp)
    return (bits * (1 << np.arange(bpp - 1, -1, -1))).sum(1).astype(np.uint16).reshape(h, w)


def read_frame(path, meta, i):
    w, h, bpp = meta[0], meta[1], meta[2]
    with open(path, 'rb') as f:
        f.seek(meta[5][i])
        buf = f.read(w * h * bpp // 8)
    return unpack(buf, w, h, bpp)


# Malvar-He-Cutler 5x5 kernels (/8)
_G_AT_RB = np.array([[0, 0, -1, 0, 0], [0, 0, 2, 0, 0], [-1, 2, 4, 2, -1], [0, 0, 2, 0, 0], [0, 0, -1, 0, 0]], np.float32) / 8
_RB_AT_G_ROW = np.array([[0, 0, .5, 0, 0], [0, -1, 0, -1, 0], [-1, 4, 5, 4, -1], [0, -1, 0, -1, 0], [0, 0, .5, 0, 0]], np.float32) / 8
_RB_AT_G_COL = _RB_AT_G_ROW.T.copy()
_RB_AT_BR = np.array([[0, 0, -1.5, 0, 0], [0, 2, 0, 2, 0], [-1.5, 0, 6, 0, -1.5], [0, 2, 0, 2, 0], [0, 0, -1.5, 0, 0]], np.float32) / 8


def demosaic_rggb(c):
    h, w = c.shape
    r = np.zeros((h, w), bool); r[0::2, 0::2] = True
    b = np.zeros((h, w), bool); b[1::2, 1::2] = True
    g = ~(r | b)
    gr_row = np.zeros((h, w), bool); gr_row[0::2, 1::2] = True     # green in a red row
    gb_row = np.zeros((h, w), bool); gb_row[1::2, 0::2] = True     # green in a blue row
    k = lambda kern: convolve(c, kern, mode='mirror')
    g_rb, rb_g_row, rb_g_col, rb_br = k(_G_AT_RB), k(_RB_AT_G_ROW), k(_RB_AT_G_COL), k(_RB_AT_BR)
    R = np.where(r, c, 0); G = np.where(g, c, g_rb); B = np.where(b, c, 0)
    R = np.where(gr_row, rb_g_row, R); R = np.where(gb_row, rb_g_col, R); R = np.where(b, rb_br, R)
    B = np.where(gb_row, rb_g_row, B); B = np.where(gr_row, rb_g_col, B); B = np.where(r, rb_br, B)
    return np.stack([R, G, B], -1)


def filmic(x, shoulder=0.9):
    """toe + soft shoulder (Hable-like), maps 0..inf -> 0..1, linear-ish in the mids"""
    A, B, C, D, E, F = 0.22, 0.30, 0.10, 0.20, 0.01, 0.30
    f = lambda v: ((v * (A * v + C * B) + D * E) / (v * (A * v + B) + D * F)) - E / F
    W = 6.0
    return np.clip(f(x * 2.0) / f(np.float32(W)), 0, 1)


def srgb_gamma(x):
    return np.where(x <= 0.0031308, 12.92 * x, 1.055 * np.power(np.maximum(x, 1e-8), 1 / 2.4) - 0.055)


class Look:
    def __init__(self, black, white, wb, ev, sat, warmth, bp=0.02, shadow=(-0.09, 0.28, -0.11), contrast=0.55,
                 natural=False):
        self.natural = natural
        self.bp = np.float32(bp)
        self.shadow = np.array(shadow, np.float32)
        self.contrast = np.float32(contrast)
        self.black, self.white = black, white
        self.wb = np.array(wb, np.float32)
        self.gain = np.float32(2 ** ev)
        self.sat = np.float32(sat)
        self.warm = np.array([1 + warmth, 1, 1 - warmth], np.float32)
        self.m = cam_to_srgb()

    def render(self, raw, out_w):
        c = (raw.astype(np.float32) - self.black) / (self.white - self.black)
        c = np.clip(c, -0.1, 1.2)      # keep the noise below black: clipping it at 0 lifts shadows,
                                       # and the WB gains turn that lift magenta
        h, w = c.shape
        c[0::2, 0::2] *= self.wb[0]; c[0::2, 1::2] *= self.wb[1]; c[1::2, 0::2] *= self.wb[1]; c[1::2, 1::2] *= self.wb[2]
        rgb = demosaic_rggb(c)
        rgb = (rgb @ self.m.T) * self.gain * self.warm
        if self.natural:
            # plain: camera colour, plain sRGB gamma, only a soft knee so highlights don't hard-clip
            rgb = np.maximum(rgb, 0)
            k = np.float32(0.8)
            rgb = np.where(rgb > k, k + (1 - k) * (1 - np.exp(-(rgb - k) / (1 - k))), rgb)
            if self.sat != 1:
                y = (rgb @ np.array([0.2126, 0.7152, 0.0722], np.float32))[..., None]
                rgb = np.maximum(y + (rgb - y) * self.sat, 0)
            out = srgb_gamma(rgb)
            if out_w and out_w != w:
                out = resize(out, out_w, int(round(h * out_w / w / 2)) * 2)
            return (np.clip(out, 0, 1) * 65535 + 0.5).astype(np.uint16)
        rgb = np.maximum((rgb - self.bp) / (1 - self.bp), 0)    # black point (flare / contrast)
        y = (rgb @ np.array([0.2126, 0.7152, 0.0722], np.float32))[..., None]
        rgb = np.maximum(y + (rgb - y) * self.sat, 0)
        out = srgb_gamma(filmic(rgb))
        # shadow tint: the fixed matrix leaves dim, heavily boosted tones magenta (M02-1726 at +2.8 EV:
        # neutral desk shadows R57 G42 B63); pull green back in the lower tones only
        L = out @ np.array([0.2126, 0.7152, 0.0722], np.float32)
        wsh = (np.clip(1 - L / 0.55, 0, 1) ** 1.5)[..., None]
        out = out * (1 + wsh * self.shadow)
        # S-curve for depth (display-referred), pivot at 0.45
        if self.contrast:
            out = np.clip(out, 0, 1)
            out = out + self.contrast * out * (1 - out) * (out - 0.45) * 2.2
        if out_w and out_w != w:
            out_h = int(round(h * out_w / w / 2)) * 2
            out = resize(out, out_w, out_h)
        return (np.clip(out, 0, 1) * 65535 + 0.5).astype(np.uint16)


def resize(img, ow, oh):
    """area-ish downscale: box filter by integer-free interpolation (separable linear)"""
    h, w, _ = img.shape
    ys = (np.arange(oh) + 0.5) * h / oh - 0.5
    xs = (np.arange(ow) + 0.5) * w / ow - 0.5
    # light pre-blur against aliasing when shrinking
    s = w / ow
    if s > 1.2:
        from scipy.ndimage import gaussian_filter
        img = gaussian_filter(img, sigma=(0.45 * s, 0.45 * s, 0))
    y0 = np.clip(np.floor(ys).astype(int), 0, h - 1); y1 = np.clip(y0 + 1, 0, h - 1); fy = (ys - y0)[:, None, None]
    x0 = np.clip(np.floor(xs).astype(int), 0, w - 1); x1 = np.clip(x0 + 1, 0, w - 1); fx = (xs - x0)[None, :, None]
    a = img[y0][:, x0] * (1 - fx) + img[y0][:, x1] * fx
    b = img[y1][:, x0] * (1 - fx) + img[y1][:, x1] * fx
    return (a * (1 - fy) + b * fy).astype(np.float32)


def auto_wb_ev(path, meta, n=12, hi_cap=2.5):
    """grey-world on mid-tone, low-chroma pixels of n frames spread over the clip; exposure from
    the clip's luminance (after WB and matrix)"""
    w, h, bpp, black, white, offs = meta
    idx = np.linspace(0, len(offs) - 1, min(n, len(offs))).astype(int)
    sums = np.zeros(3); lum = []
    m = cam_to_srgb()
    for i in idx:
        c = (read_frame(path, meta, i).astype(np.float32) - black) / (white - black)
        r, g1, g2, b = c[0::2, 0::2], c[0::2, 1::2], c[1::2, 0::2], c[1::2, 1::2]
        g = (g1 + g2) / 2
        q = np.stack([r, g, b], -1).reshape(-1, 3)
        q = q[(q.max(1) < 0.9) & (q.min(1) > 0.01)]
        sums += np.median(q, 0) if len(q) else 0
    wb = sums[1] / np.maximum(sums, 1e-6)
    # exposure: median luminance -> 0.18 linear, keep 99.5 pct below ~2.5 (filmic shoulder)
    for i in idx[::2]:
        c = (read_frame(path, meta, i).astype(np.float32) - black) / (white - black)
        q = np.stack([c[0::2, 0::2] * wb[0], (c[0::2, 1::2] + c[1::2, 0::2]) / 2 * wb[1], c[1::2, 1::2] * wb[2]], -1)
        y = np.maximum(q.reshape(-1, 3) @ m.T, 0) @ np.array([0.2126, 0.7152, 0.0722])
        lum.append(y)
    y = np.concatenate(lum)
    med, hi = np.median(y), np.percentile(y, 99.5)
    gain = min(0.18 / max(med, 1e-4), hi_cap / max(hi, 1e-4))
    return wb, float(np.log2(gain))


_G = {}


def _init(path, meta, look, out_w):
    _G.update(path=path, meta=meta, look=look, out_w=out_w)


def _work(i):
    return _G['look'].render(read_frame(_G['path'], _G['meta'], i), _G['out_w']).tobytes()


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('clip'); ap.add_argument('out')
    ap.add_argument('--still', type=int, default=None)
    ap.add_argument('--width', type=int, default=1920)
    ap.add_argument('--crf', type=int, default=18)
    ap.add_argument('--look', choices=['natural', 'graded'], default='natural',
                    help='natural (default): camera colour, plain gamma, no grade; graded: filmic + contrast + tint')
    ap.add_argument('--ev', type=float, default=None, help='on top of auto exposure')
    ap.add_argument('--wb', default='auto')
    ap.add_argument('--sat', type=float, default=None)
    ap.add_argument('--warmth', type=float, default=None)
    ap.add_argument('--frames', type=int, default=0)
    ap.add_argument('--blackpoint', type=float, default=0.02, help='linear, after exposure')
    ap.add_argument('--jobs', type=int, default=os.cpu_count())
    ap.add_argument('--denoise', type=float, default=0, help='ffmpeg hqdn3d strength, 0 = off')
    a = ap.parse_args()
    meta = scan(a.clip)
    w, h, bpp, black, white, offs = meta
    if not offs:
        sys.exit('no frames (is it an uncompressed MLV? lossless clips: run mlvcrx first)')
    nat = a.look == 'natural'
    for k, dn, dg in (('ev', 0.0, -0.1), ('sat', 1.0, 1.2), ('warmth', 0.0, 0.03)):
        if getattr(a, k) is None:
            setattr(a, k, dn if nat else dg)
    wb, ev = auto_wb_ev(a.clip, meta, hi_cap=1.2 if nat else 2.5)
    if a.wb != 'auto':
        wb = np.array([float(v) for v in a.wb.split(',')])
    ev += a.ev
    print('%dx%d %d-bit, %d frames, black %d white %d; WB %.3f %.3f %.3f, exposure %+.2f EV' %
          (w, h, bpp, len(offs), black, white, wb[0], wb[1], wb[2], ev), file=sys.stderr)
    look = Look(black, white, wb, ev, a.sat, a.warmth, a.blackpoint, natural=nat)
    if a.still is not None:
        img = look.render(read_frame(a.clip, meta, a.still), a.width)
        ih, iw = img.shape[:2]
        subprocess.run(['ffmpeg', '-loglevel', 'error', '-y', '-f', 'rawvideo', '-pix_fmt', 'rgb48le',
                        '-s', '%dx%d' % (iw, ih), '-i', '-', a.out], input=img.tobytes(), check=True)
        return
    n = len(offs) if not a.frames else min(a.frames, len(offs))
    ow = a.width; oh = int(round(h * ow / w / 2)) * 2
    with open(a.clip, 'rb') as f:   # frame rate from the MLVI header
        hd = f.read(0x34)
    fn, fd = struct.unpack('<II', hd[0x2c:0x34]) if len(hd) >= 0x34 else (24000, 1001)
    vf = ['format=yuv420p']
    if a.denoise:
        vf.insert(0, 'hqdn3d=%g:%g:%g:%g' % (a.denoise, a.denoise / 2, a.denoise * 1.5, a.denoise * 1.5))
    ff = subprocess.Popen(['ffmpeg', '-loglevel', 'error', '-y', '-f', 'rawvideo', '-pix_fmt', 'rgb48le',
                           '-s', '%dx%d' % (ow, oh), '-r', '%d/%d' % (fn or 24000, fd or 1001), '-i', '-',
                           '-vf', ','.join(vf), '-c:v', 'libx264', '-crf', str(a.crf), '-preset', 'slow',
                           '-movflags', '+faststart', a.out], stdin=subprocess.PIPE)
    with Pool(a.jobs, initializer=_init, initargs=(a.clip, meta, look, ow)) as pool:
        for k, b in enumerate(pool.imap(_work, range(n), chunksize=2)):
            ff.stdin.write(b)
            if k % 50 == 0:
                print('\r%d / %d' % (k, n), end='', file=sys.stderr)
    ff.stdin.close()
    sys.exit(ff.wait())


if __name__ == '__main__':
    main()
