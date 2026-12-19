#!/usr/bin/env python3
"""Check an M50 ML card before a shoot: is the build current, and are risky TEST settings on?

    doctor.py CARD_MOUNTPOINT

Read only. Looks at autoexec.bin and ML/modules against the latest build zip, the saved RAW video
settings (ML/SETTINGS/mlv_lite.cfg), which modules load at boot (ML/SETTINGS/*.en), crash logs,
log sizes and free space, and prints what to fix, most important first.
"""
import hashlib
import os
import re
import shutil
import sys
import zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
ZIP = os.path.join(HERE, '..', '..', 'platform', 'M50.110', 'build', 'magiclantern.zip')

# (config key, bad when, message)
RISKY = [
    ('raw.photo.lv.vdfix', lambda v: v != 0, 'Photo LV VD fix is ON: made the dark band worse in tests. Turn it OFF.'),
    ('raw.photo.lv.expcode', lambda v: v != 0, 'Exposure code (test) is set: it forces Canon FrameData every frame. Set OFF.'),
    ('raw.lossless.movie', lambda v: v != 0, 'Lossless in movie mode is ON in the menu, but ML keeps it off (Canon takes the encoder buffers back in movie mode). Harmless; turn it OFF to avoid confusion.'),
    ('raw.movie4k.fps', lambda v: v != 0, '4K movie is slowed to 15 or 12 fps (the 1440p / 1620p presets). Fine for those; pick another preset for Canon 4K at 23.98.'),
    ('raw.preset2', lambda v: v == 9, 'Quick setup is "TEST Open Gate 3x3": it does not work yet (picture repeats). Pick OpenGate.'),
    ('raw.preset2', lambda v: v == 18, 'Quick setup is "BEST 1080p lossless (4K movie)": new (2026-12-02); movie mode, Canon size 4K. If a take stalls, restart.'),
    ('raw.preset2', lambda v: 16 <= v <= 17, 'Quick setup is test T7 or T8: fine for testing, pick a normal preset for shooting.'),
    ('raw.output_format', lambda v: v == 5, 'Data format "11...8-bit lossless" can give clips the converter cannot decode. Use 12-bit lossless.'),
    ('raw.pre-record', lambda v: v != 0, 'Pre-record is ON: holds the buffer, untested on the M50.'),
]


def md5(path):
    h = hashlib.md5()
    with open(path, 'rb') as f:
        for b in iter(lambda: f.read(1 << 20), b''):
            h.update(b)
    return h.hexdigest()


def read_cfg(path):
    out = {}
    try:
        for ln in open(path, encoding='latin-1'):
            m = re.match(r'\s*([\w.\-]+)\s*=\s*(-?\d+)', ln)
            if m:
                out[m.group(1)] = int(m.group(2))
    except OSError:
        pass
    return out


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 1
    mp = sys.argv[1]
    fix, info = [], []

    # build on the card vs the latest build
    if not os.path.exists(os.path.join(mp, 'autoexec.bin')):
        fix.append('No autoexec.bin: this card will not start ML.')
    if os.path.exists(ZIP):
        with zipfile.ZipFile(ZIP) as z:
            stale = []
            for n in z.namelist():
                if not (n == 'autoexec.bin' or n.startswith('ML/modules/')) or n.endswith('/'):
                    continue
                p = os.path.join(mp, n)
                if not os.path.exists(p):
                    stale.append(n + ' (missing)')
                    continue
                if hashlib.md5(z.read(n)).hexdigest() != md5(p):
                    stale.append(n)
            if stale:
                fix.append('Card build differs from the latest PC build: %s. Run card.sh update.' %
                           ', '.join(os.path.basename(s) for s in stale[:6]) + (' ...' if len(stale) > 6 else ''))
            else:
                info.append('Build on the card = latest PC build.')
    else:
        info.append('No PC build zip to compare against.')

    # saved RAW video settings
    cfg = read_cfg(os.path.join(mp, 'ML', 'SETTINGS', 'mlv_lite.cfg'))
    if cfg:
        for k, bad, msg in RISKY:
            if k in cfg and bad(cfg[k]):
                fix.append(msg)
        if cfg.get('raw.video.enabled', 0) == 0:
            info.append('RAW video is OFF in the saved settings.')
    else:
        info.append('No saved RAW video settings (ML/SETTINGS/mlv_lite.cfg): defaults apply.')

    # modules loaded at boot
    sd = os.path.join(mp, 'ML', 'SETTINGS')
    en = sorted(f[:-3] for f in os.listdir(sd) if f.lower().endswith('.en')) if os.path.isdir(sd) else []
    if 'rawdump' in [e.lower() for e in en]:
        info.append('rawdump module loads at boot (developer tests). Its Open Gate tests can fill both firmware '
                    'patch slots; ML ISO then falls back to re-sending (may flash).')
    if en:
        info.append('Modules enabled: ' + ', '.join(en))

    # crash logs, log sizes, space
    crashes = [f for f in os.listdir(mp) if re.match(r'(CRASH|ASSERT)\d+\.LOG$', f, re.I)]
    if crashes:
        info.append('%d crash log(s) in the card root: card.sh report shows them.' % len(crashes))
    con = os.path.join(mp, 'ML', 'LOGS', 'CONSOLE.LOG')
    if os.path.exists(con) and os.path.getsize(con) > 8 << 20:
        info.append('CONSOLE.LOG is %d MB (grows every boot); fine, but slower to read.' % (os.path.getsize(con) >> 20))
    try:
        du = shutil.disk_usage(mp)
        gb = du.free / 1e9
        mins = du.free / 40e6 / 60          # ~40 MB/s lossless
        (fix if gb < 4 else info).append('Free space %.1f GB (~%d min of 1080p lossless).' % (gb, mins))
    except OSError:
        pass

    print('== Fix before shooting' if fix else '== Nothing to fix')
    for m in fix:
        print('   - ' + m)
    print('== Info')
    for m in info:
        print('   - ' + m)
    return 1 if fix else 0


if __name__ == '__main__':
    sys.exit(main())
