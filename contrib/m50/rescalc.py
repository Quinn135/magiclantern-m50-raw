#!/usr/bin/env python3
"""What resolutions the M50 can record, and for how long: from measured numbers, not guesses.

    rescalc.py                 table of every readout x size x frame rate
    rescalc.py W H FPS [FMT]   one setting (FMT: 12L 14L 10U 12U 14U; default 12L)
    rescalc.py --check         compare the model with real takes on the card (needs the clips' info)

Model (all measured on this camera, 2026-11-28 .. 12-01):
- readouts: the sensor areas Canon really sends (CONSOLE.LOG "Readout:" lines)
- 12-bit lossless frames are 38..54% of 14-bit uncompressed (busy scene / high ISO = more);
  14-bit lossless 57..64%. "typ" uses 45% / 60%, "worst" 54% / 66%
- card speed depends on the write size (81 takes): 34 MB/s at 3 MB writes .. 82 at 21 MB;
  above 21 MB it is UNMEASURED (the model assumes no gain beyond 82 MB/s); the "Writes:" line the
  camera now prints after every "Take:" line (count and MB/s for <8, 8-16, 16-24, 24+ MB writes,
  shown by card.sh report) will measure it. 90% of the card speed is kept as margin
- lossless takes write up to min(32 frames, 30 MB) at once (was 16 frames / 24 MB, before that 6
  frames); uncompressed movie takes write up to 16 frames
- buffer: 51 MB of shoot memory in every mode ("Shoot memory: 51MB"). Photo-mode lossless adds the
  encoder's two ~42 MB rings (frames packed up to 2 per slot): ~100 MB effective (take M30-2028,
  2880x1168 at 76 MB/s on old 6-frame writes, ran 16 s). Movie mode (uncompressed, no rings): 51 MB
- lossless encoder: ran fine up to ~80 Mpixel/s (2880x1168 @ 23.98, 2008x1336 @ 29.97);
  more than that is untested
"""
import sys

MB = 1 << 20
CARD = [(3, 34), (6, 50), (9, 57), (12, 60), (15, 62), (18, 72), (21, 82)]   # MB write -> MB/s
BUFFER_MOVIE = 51 * MB     # shoot memory only
BUFFER_PHOTO_L = 100 * MB  # shoot memory + lossless encoder rings
ENC_TESTED = 81e6          # pixels / s the lossless encoder has done on the camera

# name, mode on the camera, active WxH, sampling, real-detail note, fps choices, movie mode?
READOUTS = [
    ('5x 1:1', 'photo M, magnify 5x', 4200, 1168, '1:1', [23.976, 20, 15, 12, 29.97], False),
    ('4K movie 1:1', 'movie, Canon size 4K', 4280, 2160, '1:1', [23.976, 25], True),
    ('1x Open Gate', 'photo M, 1x', 2008, 804, '3x5', [23.976, 29.97, 50, 59.94], False),
    ('FHD movie', 'movie, Canon size FHD', 2008, 1128, '3x3', [23.976, 29.97, 59.94], True),
]
WIDTHS = [1280, 1600, 1920, 2240, 2560, 2880, 3072, 3520, 4096]
# typical / worst fraction of 14-bit uncompressed
FMT = {'12L': (0.45, 0.54, 'lossless 12-bit'), '14L': (0.60, 0.66, 'lossless 14-bit'),
       '10U': (10 / 14., 10 / 14., '10-bit uncompressed'), '12U': (12 / 14., 12 / 14., '12-bit uncompressed'),
       '14U': (1.0, 1.0, '14-bit uncompressed')}


def card_speed(write_mb):
    if write_mb <= CARD[0][0]:
        return CARD[0][1] * write_mb / CARD[0][0]
    for (m0, s0), (m1, s1) in zip(CARD, CARD[1:]):
        if write_mb <= m1:
            return s0 + (s1 - s0) * (write_mb - m0) / (m1 - m0)
    return CARD[-1][1]


def buffer_for(movie):
    return BUFFER_MOVIE if movie else BUFFER_PHOTO_L


def take(w, h, fps, fmt='12L', worst=False, movie=None):
    """-> (frame MB, needed MB/s, card MB/s, seconds or None = continuous)
    movie: movie-mode readout (uncompressed, 51 MB buffer, 16-frame writes); default: not lossless"""
    if movie is None:
        movie = fmt[-1] != 'L'
    frac = FMT[fmt][1 if worst else 0]
    frame = w * h * 14 / 8 * frac
    need = frame * fps
    write = min(16 * frame, 30 * MB) if movie else min(32 * frame, 30 * MB)
    card = card_speed(write / MB) * MB * 0.9
    if need <= card:
        return frame / MB, need / MB, card / MB, None
    return frame / MB, need / MB, card / MB, buffer_for(movie) / (need - card)   # time to fill


def verdict(sec):
    if sec is None:
        return 'continuous'
    return '~%d s' % sec if sec >= 1 else 'under 1 s'


def sizes(aw, ah):
    """candidate sizes inside a readout: menu widths x (tallest, 16:9, 2.39:1)"""
    out = set()
    for w in [x for x in WIDTHS if x <= aw] + [aw - aw % 8]:
        for h in (ah, round(w * 9 / 16), round(w / 2.39)):
            h = min(ah, h)
            h -= h % 2
            if h >= 400:
                out.add((w, h))
    return sorted(out, key=lambda x: x[0] * x[1])


def biggest(aw, ah, fps, f, min_sec, worst, movie=False):
    best = None
    for w, h in sizes(aw, ah):
        s = take(w, h, fps, f, worst, movie)[3]
        if s is None or s >= min_sec:
            best = (w, h)
    return best


def table():
    print(__doc__.split('\n')[0])
    print('Biggest size per readout and frame rate (typical scene; busy / high-ISO scene in brackets)')
    for name, how, aw, ah, samp, fpss, movie in READOUTS:
        fmts = ['10U'] if movie else ['12L', '14L']
        print('\n== %s (%s): %dx%d of real %s pixels%s' % (name, how, aw, ah, samp,
              '; movie mode records uncompressed only' if movie else ''))
        for fps in fpss:
            for f in fmts:
                cells = []
                for min_sec, label in ((None, 'continuous'), (10, '10 s'), (3, '3 s')):
                    t = biggest(aw, ah, fps, f, min_sec if min_sec else 1e9, False, movie)
                    b = biggest(aw, ah, fps, f, min_sec if min_sec else 1e9, True, movie)
                    ts = '%dx%d' % t if t else '-'
                    bs = '%dx%d' % b if b else '-'
                    cells.append('%s %s%s' % (label, ts, '' if bs == ts else ' (%s)' % bs))
                t = biggest(aw, ah, fps, f, 1e9, False, movie)
                enc = ''
                if t and f[-1] == 'L' and t[0] * t[1] * fps > ENC_TESTED:
                    enc = '  [encoder speed untested above %.0f Mpx/s]' % (ENC_TESTED / 1e6)
                print('   %6s fps %-4s %s%s' % (('%.3f' % fps).rstrip('0').rstrip('.'), f, ' | '.join(cells), enc))


def check():
    """real takes: did the model call them right?"""
    real = [  # clip, w, h, fps, fmt, frame MB measured, seconds recorded, how it ended
        ('M01-0747', 2880, 1168, 23.976, '12L', 2.46, 28.9, 'stopped by you, no drops'),
        ('M30-2028', 2880, 1168, 23.976, '12L', 3.17, 16.1, 'ran 16 s (old 6-frame writes)'),
        ('M01-0744', 2560, 1090, 23.976, '12L', 2.21, 10.1, 'stopped by you'),
        ('M29-0022', 2560, 1090, 23.976, '12L', 1.98, 46.0, 'stopped by you'),
        ('M01-0750', 1920, 490, 59.94, '12L', 0.78, 16.6, 'stopped by you'),
        ('M29-1444', 1920, 648, 59.94, '12L', 0.92, 4.1, 'buffer filled (old 6-frame writes)'),
        ('M01-0137', 2008, 1336, 29.97, '12L', 2.19, 16.0, '(broken frames, but data rate real)'),
    ]
    print('clip       setting               measured MB/s   model says (with measured frame size)')
    for c, w, h, fps, f, fr, sec, how in real:
        frac = fr * MB / (w * h * 14 / 8)
        need = fr * fps
        old = 'old' in how                      # before 2026-12-01: 6 frames per write
        write = 6 * fr if old else min(32 * fr, 30)
        buf = 51 if c == 'M29-1444' else 100    # takes before 2026-11-30 had no encoder rings
        card = card_speed(write) * 0.9
        s = None if need <= card else buf / (need - card)
        print('%-10s %4dx%-4d @%-6.2f %s   %5.1f          %-12s  recorded %.0f s: %s  (%.0f%% of 14-bit)' % (
            c, w, h, fps, f, need, verdict(s), sec, how, frac * 100))


def main():
    a = sys.argv[1:]
    if '--check' in a:
        return check()
    if len(a) >= 3:
        w, h, fps = int(a[0]), int(a[1]), float(a[2])
        f = a[3] if len(a) > 3 else '12L'
        fr, need, card, s = take(w, h, fps, f)
        _, need2, _, s2 = take(w, h, fps, f, worst=True)
        print('%dx%d @ %g fps, %s: %.2f MB/frame, needs %.0f MB/s (busy scene %.0f), card ~%.0f -> %s (busy: %s)' % (
            w, h, fps, FMT[f][2], fr, need, need2, card, verdict(s), verdict(s2)))
        if f[-1] == 'L' and w * h * fps > ENC_TESTED:
            print('  above the lossless encoder speed tested so far (%.0f Mpixel/s)' % (ENC_TESTED / 1e6))
        return 0
    table()
    return 0


if __name__ == '__main__':
    sys.exit(main())
