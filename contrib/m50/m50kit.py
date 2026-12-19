#!/usr/bin/env python3
"""Everything off the M50's card in one go: Canon videos and photos, and the RAW clips
converted, rendered and with the phone's sound.

    python3 m50kit.py CLIPS [--audio PHONE.m4a ...] [--out OUT] [--dng] [--width 1920] [--no-raw]

CLIPS: the camera card (its DCIM/100CANON is used), a folder of .MLV files, or single .MLV files.
Canon's own files (MVI_*.MP4 videos with sound, IMG_*.JPG / .CR3 photos) are copied to
  canon/YYYY-MM-DD/     by the day they were taken (already copied ones are skipped)
For each RAW clip, into OUT (default: ./m50-out):
  converted/NAME.MLV    uncompressed (lossless clips decoded by mlvcrx; MLV App opens these)
  videos/NAME.mp4       plain 1080p render (rawgrade.py, natural look)
  videos/NAME_sound.mp4 the same with the phone's sound (with --audio; audiosync.py)
  videos/NAME.wav       that sound alone, for Resolve
  dng/NAME/             CinemaDNG frames for Resolve (with --dng)
Finished steps are skipped when run again, so new phone recordings can be added later.
Needs: Python 3 with numpy and scipy, ffmpeg; mlvcrx next to this script.
"""
import argparse, glob, os, subprocess, sys

HERE = os.path.dirname(os.path.abspath(__file__))


def run(cmd):
    print('  $', ' '.join(os.path.basename(c) if i == 0 else c for i, c in enumerate(cmd)))
    return subprocess.run(cmd).returncode == 0


CANON_EXT = ('.MP4', '.MOV', '.JPG', '.JPEG', '.CR3', '.CR2', '.HEIF', '.HIF')


def import_canon(a):
    """copy Canon's videos and photos into OUT/canon/DATE/, skipping ones already there (same size)"""
    import shutil, datetime as dt
    dirs = []
    for c in a.clips:
        if os.path.isdir(os.path.join(c, 'DCIM')):
            dirs += sorted(d for d in glob.glob(os.path.join(c, 'DCIM', '*')) if os.path.isdir(d))
        elif os.path.isdir(c):
            dirs.append(c)
    n = skipped = total = 0
    for d in dirs:
        for f in sorted(os.listdir(d)):
            src = os.path.join(d, f)
            if not f.upper().endswith(CANON_EXT) or not os.path.isfile(src):
                continue
            day = dt.datetime.fromtimestamp(os.path.getmtime(src)).strftime('%Y-%m-%d')
            dst_dir = os.path.join(a.out, 'canon', day)
            dst = os.path.join(dst_dir, f)
            size = os.path.getsize(src)
            if os.path.exists(dst) and os.path.getsize(dst) == size:
                skipped += 1; continue
            os.makedirs(dst_dir, exist_ok=True)
            shutil.copy2(src, dst + '.part')
            os.replace(dst + '.part', dst)
            n += 1; total += size
            print('  copied %s -> canon/%s/' % (f, day))
    if n or skipped:
        print('Canon files: %d copied (%d MB), %d already there' % (n, total >> 20, skipped))


def find_mlvcrx():
    """the converter: next to this script (the M50-TOOLS kit) or in mlvcrx/ (the source tree).
    On a card or USB stick it may not be allowed to run (exFAT): then a runnable copy is used."""
    import shutil, stat, tempfile
    for c in (os.path.join(HERE, 'mlvcrx'), os.path.join(HERE, 'mlvcrx', 'mlvcrx')):
        if not os.path.isfile(c):
            continue
        if os.access(c, os.X_OK):
            return c
        try:
            os.chmod(c, os.stat(c).st_mode | stat.S_IXUSR)
            if os.access(c, os.X_OK):
                return c
        except OSError:
            pass
        t = os.path.join(tempfile.gettempdir(), 'mlvcrx-m50kit')
        shutil.copy(c, t)
        os.chmod(t, 0o755)
        return t
    sys.exit('mlvcrx not found next to this script (in M50-TOOLS it is the file "mlvcrx")')


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('clips', nargs='+')
    ap.add_argument('--audio', action='append', default=[], help='phone recording (repeat for more)')
    ap.add_argument('--out', default='m50-out')
    ap.add_argument('--dng', action='store_true')
    ap.add_argument('--width', default='1920')
    ap.add_argument('--no-raw', action='store_true', help='only copy Canon videos and photos (fast)')
    a = ap.parse_args()
    import_canon(a)
    if a.no_raw:
        print('done: %s' % os.path.abspath(a.out)); return

    mlvcrx = find_mlvcrx()
    files = []
    for c in a.clips:
        if os.path.isdir(os.path.join(c, 'DCIM', '100CANON')):
            c = os.path.join(c, 'DCIM', '100CANON')
        files += sorted(glob.glob(os.path.join(c, '*.MLV'))) if os.path.isdir(c) else [c]
    files = [f for f in files if os.path.getsize(f) > 1 << 20]     # 0-frame takes are ~4 KB
    if not files:
        print('no RAW clips'); return
    conv, vids, dngs = (os.path.join(a.out, d) for d in ('converted', 'videos', 'dng'))
    os.makedirs(conv, exist_ok=True); os.makedirs(vids, exist_ok=True)
    py = sys.executable
    done = []
    for f in files:
        name = os.path.splitext(os.path.basename(f))[0]
        c = os.path.join(conv, name + '.MLV')
        v = os.path.join(vids, name + '.mp4')
        ready = os.path.exists(c) and os.path.exists(v) and (not a.dng or os.path.isdir(os.path.join(dngs, name)))
        print('%s (%d MB)%s' % (name, os.path.getsize(f) >> 20, ': already done' if ready else ''))
        if not os.path.exists(c) and not run([mlvcrx, f, c]):
            if not os.path.exists(c) or os.path.getsize(c) < 1 << 20:
                print('  conversion failed, skipped'); continue
            print('  some frames could not be decoded (see above); the rest is used')
        if not os.path.exists(v):
            run([py, os.path.join(HERE, 'rawgrade.py'), c, v, '--width', a.width])
        if a.dng and not os.path.isdir(os.path.join(dngs, name)):
            run([mlvcrx, f, '--dng', os.path.join(dngs, name)])
        done.append(c)
    if a.audio and done:
        cmd = [py, os.path.join(HERE, 'audiosync.py')]
        for p in a.audio:
            cmd += ['--audio', p]
        run(cmd + done + ['--out', vids, '--video', vids])
    print('done: %s' % os.path.abspath(a.out))


if __name__ == '__main__':
    main()
