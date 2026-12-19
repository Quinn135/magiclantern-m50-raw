#!/usr/bin/env python3
"""Sound for M50 RAW clips from a phone recording made at the same time.

    audiosync.py --audio PHONE.m4a [--audio PHONE2.m4a ...] CLIP.MLV [CLIP2.MLV ...] [options]

Matches each clip to the phone recording by the clocks, then makes it exact with a clap:
  1. clocks: the clip's start comes from its RTCI block (camera clock, to the second) and the
     recording's start from its file (creation_time tag, a date in the file name, or end time
     minus length). Time zones don't matter: whole hours between the clocks are dropped, so the
     clocks only need to agree within 30 minutes. --offset S is camera minus phone if you know it
     (e.g. from --clock-photo). Clock-only sync is good to about +-0.5 s (the camera clock only
     counts whole seconds).
  2. clap (clap once in front of the lens soon after REC): the fastest motion in the first
     seconds of the picture is the clap frame; the sharpest bang within +-1.2 s of where the
     clocks put it is the clap in the sound. Both found -> exact to a frame. Clips where it isn't
     clear keep the clock sync, corrected by the median clap offset of the others, if any.

Writes CLIP.wav (48 kHz, exactly as long as the clip: drop it next to the DNGs in Resolve) into
--out (default: next to the clip). With --video DIR, a rendered CLIP*.mp4 found there (e.g. from
rawgrade.py) also gets a copy with sound: CLIP_sound.mp4.
Clips: uncompressed MLVs (card.sh import / mlvcrx output). Lossless originals: convert them first.

    --clock-photo IMG.JPG HH:MM:SS   photo of the phone's clock app taken with the camera:
                                     the time it shows (sets --offset)
    --audio-start "YYYY-MM-DD HH:MM:SS"   start of the (first) recording, if the file doesn't say
    --nudge S        add S seconds to every clip's sync (positive = sound later)
    --no-clap        clock sync only
"""
import argparse, datetime as dt, json, os, re, struct, subprocess, sys
import numpy as np

SR = 48000


# ---------------- clips ----------------
def mlv_info(path):
    """-> dict(start=datetime of the first frame (camera clock, naive), fps, frames, w, h, bpp,
    black, white, offs=[frame data offsets], ts=[frame timestamps us])"""
    info = dict(offs=[], ts=[], rtc=None, rtc_us=0, fps=None)
    with open(path, 'rb') as f:
        while True:
            hd = f.read(16)
            if len(hd) < 16:
                break
            t = hd[:4]
            sz, ts = struct.unpack('<IQ', hd[4:16])
            if sz < 16:
                break
            if t == b'MLVI':
                b = f.read(sz - 16)
                fn, fd = struct.unpack('<II', b[0x1c:0x24])
                info['fps'] = fn / fd if fd else None
                continue
            if t == b'RAWI':
                b = f.read(sz - 16)
                info['w'], info['h'] = struct.unpack('<HH', b[:4])
                v = struct.unpack('<9i', b[4:40])
                info['bpp'], info['black'], info['white'] = v[6], v[7], v[8]
                continue
            if t == b'RTCI' and info['rtc'] is None:
                b = f.read(sz - 16)
                s, mi, h, md, mo, y = struct.unpack('<6H', b[:12])
                info['rtc'] = dt.datetime(1900 + y, mo + 1, md, h, mi, s)
                info['rtc_us'] = ts
                continue
            if t == b'VIDF':
                b = f.read(16)
                space = struct.unpack('<I', b[12:16])[0]
                info['offs'].append(f.tell() + space)
                info['ts'].append(ts)
                f.seek(sz - 32, 1)
                continue
            f.seek(sz - 16, 1)
    if info['rtc'] is None or not info['ts']:
        raise ValueError('no RTCI block or no frames')
    info['frames'] = len(info['ts'])
    if not info['fps'] and len(info['ts']) > 1:
        info['fps'] = 1e6 * (len(info['ts']) - 1) / (info['ts'][-1] - info['ts'][0])
    # the RTC counts whole seconds: the true moment is somewhere in [rtc, rtc + 1 s), so +0.5 s
    info['start'] = info['rtc'] + dt.timedelta(seconds=0.5 + (info['ts'][0] - info['rtc_us']) / 1e6)
    return info


def motion_curve(path, info, seconds=6.0):
    """mean frame-to-frame change of a small grey picture (raw green, no demosaic), per frame"""
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    from rawgrade import unpack
    w, h, bpp = info['w'], info['h'], info['bpp']
    n = min(info['frames'], int(seconds * info['fps']) + 1)
    prev, out = None, [0.0]
    step = max(2, (w // 160) & ~1)
    with open(path, 'rb') as f:
        for i in range(n):
            f.seek(info['offs'][i])
            raw = unpack(f.read(w * h * bpp // 8), w, h, bpp).astype(np.float32)
            g = raw[0::step, 1::step]       # one green per block (step is even: same CFA site)
            g = np.sqrt(np.maximum(g - info['black'], 0))   # roughly perceptual
            if prev is not None:
                out.append(float(np.mean(np.abs(g - prev))))
            prev = g
    return np.array(out)


def clap_frame(motion):
    """frame of the clap: the strongest motion peak, if it stands out; else None"""
    if len(motion) < 8:
        return None, 0
    m = motion.copy()
    m[:2] = 0                                # the first diffs can carry the start of the take
    k = int(np.argmax(m))
    base = np.median(m[2:]) + 1e-6
    return k, m[k] / base


# ---------------- phone recordings ----------------
def audio_start(path, override=None):
    if override:
        return dt.datetime.fromisoformat(override), 'given'
    try:
        j = json.loads(subprocess.run(['ffprobe', '-v', 'error', '-show_entries', 'format=duration:format_tags',
                                       '-of', 'json', path], capture_output=True, text=True).stdout)['format']
    except Exception:
        j = {}
    dur = float(j.get('duration', 0) or 0)
    tags = {k.lower(): v for k, v in (j.get('tags') or {}).items()}
    for key in ('creation_time', 'com.apple.quicktime.creationdate', 'date'):
        v = tags.get(key)
        if v:
            try:
                d = dt.datetime.fromisoformat(v.replace('Z', '+00:00'))
                if d.tzinfo:
                    d = d.astimezone().replace(tzinfo=None)    # local wall time, like the camera
                return d, 'file tag %s' % key
            except ValueError:
                pass
    m = re.search(r'(20\d\d)[-_.]?(\d\d)[-_.]?(\d\d)[ _T-]*(\d\d)[-_.:]?(\d\d)[-_.:]?(\d\d)', os.path.basename(path))
    if m:
        return dt.datetime(*map(int, m.groups())), 'file name'
    mt = dt.datetime.fromtimestamp(os.path.getmtime(path))
    return mt - dt.timedelta(seconds=dur), 'file time minus length'


def audio_duration(path):
    out = subprocess.run(['ffprobe', '-v', 'error', '-show_entries', 'format=duration', '-of', 'csv=p=0', path],
                         capture_output=True, text=True).stdout.strip()
    return float(out or 0)


def read_audio(path, start, dur, ch=1):
    """samples [start, start + dur) s of the recording, zero-padded outside it; float32 (n, ch)"""
    n = int(round(dur * SR))
    out = np.zeros((n, ch), np.float32)
    a0 = max(start, 0.0)
    skip = int(round((a0 - start) * SR))
    if skip >= n:
        return out
    raw = subprocess.run(['ffmpeg', '-v', 'error', '-ss', '%.6f' % a0, '-t', '%.6f' % (dur - (a0 - start)),
                          '-i', path, '-ac', str(ch), '-ar', str(SR), '-f', 'f32le', '-'],
                         capture_output=True).stdout
    s = np.frombuffer(raw, np.float32).reshape(-1, ch)[:n - skip]
    out[skip:skip + len(s)] = s
    return out


def onset_curve(mono):
    """sharpness of sound per 2 ms: rise of the short-time energy"""
    hop = SR // 500
    n = len(mono) // hop
    if n < 3:
        return np.zeros(1), hop
    e = np.sqrt(np.mean(mono[:n * hop].reshape(n, hop) ** 2, 1) + 1e-12)
    le = np.log(e)
    return np.maximum(np.diff(le, prepend=le[0]), 0) * e / (np.median(e) + 1e-9), hop


def clap_in_audio(path, center, half=1.2):
    """(time in the recording of the sharpest bang within center +- half, how much it stands out)"""
    seg = read_audio(path, center - half, 2 * half)[:, 0]
    oc, hop = onset_curve(seg)
    k = int(np.argmax(oc))
    rest = np.delete(oc, slice(max(0, k - 25), k + 25))       # +- 50 ms around the peak
    ratio = oc[k] / (np.percentile(rest, 99) + 1e-9) if len(rest) else 0
    return center - half + k * hop / SR, ratio


def write_wav(path, samples):
    import wave
    s = np.clip(samples, -1, 1)
    pcm = (s * 32767).astype('<i2')
    with wave.open(path, 'wb') as w:
        w.setnchannels(pcm.shape[1]); w.setsampwidth(2); w.setframerate(SR)
        w.writeframes(pcm.tobytes())


def photo_offset(jpg, shown):
    """camera clock minus phone clock from a photo of the phone's clock showing `shown`"""
    out = subprocess.run(['exiftool', '-s3', '-DateTimeOriginal', '-SubSecTimeOriginal', jpg],
                         capture_output=True, text=True).stdout.split()
    d = dt.datetime.strptime(out[0] + ' ' + out[1], '%Y:%m:%d %H:%M:%S')
    hh, mm, ss = map(int, shown.split(':'))
    p = d.replace(hour=hh, minute=mm, second=ss)
    off = (d - p).total_seconds()
    return off - 3600 * round(off / 3600) if abs(off) > 1800 else off   # time zones: whole hours


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0], formatter_class=argparse.RawDescriptionHelpFormatter,
                                 epilog=__doc__.split('\n', 2)[2])
    ap.add_argument('clips', nargs='+')
    ap.add_argument('--audio', action='append', required=True, help='phone recording (repeat for more)')
    ap.add_argument('--audio-start', default=None)
    ap.add_argument('--offset', type=float, default=None, help='camera clock minus phone clock, s')
    ap.add_argument('--clock-photo', nargs=2, metavar=('JPG', 'HH:MM:SS'))
    ap.add_argument('--nudge', type=float, default=0.0)
    ap.add_argument('--no-clap', action='store_true')
    ap.add_argument('--out', default=None)
    ap.add_argument('--video', default=None, help='folder with rendered CLIP*.mp4 to add the sound to')
    ap.add_argument('--stereo', action='store_true')
    a = ap.parse_args()

    recs = []
    for i, p in enumerate(a.audio):
        st, how = audio_start(p, a.audio_start if i == 0 else None)
        recs.append(dict(path=p, start=st, dur=audio_duration(p)))
        print('recording %s: starts %s (%s), %.0f s' % (os.path.basename(p), st, how, recs[-1]['dur']))

    if a.clock_photo:
        a.offset = photo_offset(*a.clock_photo)
        print('camera clock minus phone clock (from the photo): %+.1f s' % a.offset)

    clips = []
    for p in a.clips:
        try:
            info = mlv_info(p)
        except Exception as e:
            print('%s: skipped (%s)' % (p, e)); continue
        clips.append(dict(path=p, info=info))
    if not clips:
        sys.exit('no usable clips')

    # camera minus phone: given, or from the clocks with whole hours dropped (time zones)
    def rec_for(t_cam, off):
        t = t_cam - dt.timedelta(seconds=off)
        for r in recs:
            if r['start'] - dt.timedelta(seconds=5) <= t <= r['start'] + dt.timedelta(seconds=r['dur']):
                return r
        return None

    if a.offset is None:
        # try each whole-hour difference; keep the one that puts the most clips inside a recording
        best = None
        for hours in range(-14, 15):
            n = sum(1 for c in clips if rec_for(c['info']['start'], hours * 3600))
            if n and (best is None or n > best[0] or (n == best[0] and abs(hours) < abs(best[1]))):
                best = (n, hours)
        a.offset = (best[1] if best else 0) * 3600
        if best and best[1]:
            print('camera clock is %+d h from the phone (time zone): allowed for' % best[1])

    # per clip: position in the recording by the clocks, then the clap
    for c in clips:
        info = c['info']
        r = rec_for(info['start'], a.offset)
        c['rec'] = r
        if not r:
            continue
        c['pos'] = (info['start'] - dt.timedelta(seconds=a.offset) - r['start']).total_seconds()
        c['clap'] = None
        if a.no_clap:
            continue
        k, mstrength = clap_frame(motion_curve(c['path'], info))
        if k is None or mstrength < 4:
            continue
        t_video = k / info['fps']
        t_audio, astrength = clap_in_audio(r['path'], c['pos'] + t_video)
        if astrength >= 3:
            c['clap'] = t_audio - t_video - c['pos']        # correction to the clock position
            c['clapinfo'] = (k, mstrength, astrength)

    corr = [c['clap'] for c in clips if c.get('clap') is not None]
    med = float(np.median(corr)) if corr else 0.0
    # a camera clock that runs off by a steady amount shows up as the same correction in every clap
    for c in clips:
        name = os.path.basename(c['path'])
        info = c['info']
        if not c.get('rec'):
            print('%s: %s (camera clock) is not inside any recording: skipped' % (name, info['start']))
            continue
        cl = c.get('clap')
        if cl is not None and (not corr or len(corr) < 3 or abs(cl - med) < 0.8):
            fix, how = cl, 'clap at frame %d (picture x%.0f, sound x%.0f): exact' % c['clapinfo']
        elif corr:
            fix, how = med, 'clocks + the other claps (%+.2f s): about +-0.5 s' % med
        else:
            fix, how = 0.0, 'clocks only: about +-0.5 s'
        start = c['pos'] + fix + a.nudge
        dur = info['frames'] / info['fps']
        snd = read_audio(c['rec']['path'], start, dur, 2 if a.stereo else 1)
        out_dir = a.out or os.path.dirname(os.path.abspath(c['path']))
        os.makedirs(out_dir, exist_ok=True)
        stem = os.path.splitext(name)[0]
        wav = os.path.join(out_dir, stem + '.wav')
        write_wav(wav, snd)
        print('%s: %s at %.2f s in %s; %s -> %s' % (name, info['start'].strftime('%H:%M:%S'), start,
              os.path.basename(c['rec']['path']), how, wav))
        if a.video:
            vids = sorted(f for f in os.listdir(a.video) if f.startswith(stem) and f.endswith('.mp4')
                          and not f.endswith('_sound.mp4'))
            if vids:
                v = os.path.join(a.video, vids[0])
                mp4 = os.path.join(out_dir, os.path.splitext(vids[0])[0] + '_sound.mp4')
                subprocess.run(['ffmpeg', '-v', 'error', '-y', '-i', v, '-i', wav, '-map', '0:v', '-map', '1:a',
                                '-c:v', 'copy', '-c:a', 'aac', '-b:a', '192k', '-shortest', mp4], check=True)
                print('   + %s' % mp4)


if __name__ == '__main__':
    main()
