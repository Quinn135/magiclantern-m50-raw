#!/usr/bin/env python3
"""Check the camera's one-pick tests T1..T8 against the clips and log on the card (read only).

    testcheck.py CARD_MOUNTPOINT [--no-frames] [--frames N]
    testcheck.py --selftest

Finds the newest clip per test (mlvcrx --info says "preset T1 (TEST)" .. "T8"; older ones are
mentioned), reads its take from ML/LOGS/CONSOLE.LOG, looks at a few frames (framecheck.py: one
picture per frame? dark edges / black band at the bottom?) and prints one table with PASS / FAIL /
CHECK per test, then a short block to paste to Claude. Tests without a clip: "not recorded yet".
T8 also reads the last "4K photo GO:" line of ML/LOGS/OG3.TXT (SensorMode, capture size, fps).
--no-frames: skip the picture check (fast). Nothing on the card is changed.
"""
import glob
import os
import re
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
MLVCRX = os.path.join(HERE, 'mlvcrx', 'mlvcrx')

# test id -> what it asks for. kind: cont (continuous), dur (how long, encoder keeps up?),
# buf (measure the buffer), movie (4K movie slowed by ML, VD line), noband (no black band at bottom),
# photo4k (photo mode, Canon 4K readout forced by rawdump Debug test: OG3.TXT line, whole picture)
TESTS = {
    'T1': dict(w=3072, h=1168, fps=23.976, bits=12, ll=True, kind='cont',
               ask='5x 3072x1168 23.98 fps 12-bit LL: continuous'),
    'T2': dict(w=4024, h=1168, fps=15.0, bits=12, ll=True, kind='cont',
               ask='5x 4024x1168 15 fps 12-bit LL: continuous, fps really 15'),
    'T3': dict(w=4024, h=1168, fps=20.0, bits=12, ll=True, kind='dur',
               ask='5x 4024x1168 20 fps 12-bit LL: how long, encoder keeps up?'),
    'T4': dict(w=3520, h=1168, fps=23.976, bits=12, ll=True, kind='buf',
               ask='5x 3520x1168 23.98 fps 12-bit LL: how long the buffer lasts'),
    'T5': dict(w=2560, h=1440, fps=23.976, bits=10, ll=False, kind='movie', vd=None,
               ask='4K movie 2560x1440 10-bit raw, 23.98 fps (preset 1440p24): whole picture, no pink'),
    'T6': dict(w=2880, h=1620, fps=11.988, bits=10, ll=False, kind='movie', vd=None,
               ask="4K movie 2880x1620 10-bit raw, 12 fps by Canon's x2 (preset 1620p12): no pink frames"),
    'T7': dict(w=1920, h=490, fps=59.94, bits=12, ll=True, kind='noband',
               ask='1x 60p 1920x490 12-bit LL: no black band at bottom'),
    'T8': dict(w=2560, h=1440, fps=23.976, bits=12, ll=True, kind='photo4k',
               ask='photo mode, 4K readout forced (rawdump Debug): 2560x1440 12-bit LL 23.98 fps, whole picture'),
}
MIN_CONT_S = 15.0
# the 4K movie tests became real presets (2026-12-02); their clips carry these names
PRESET_TEST = {'1440p24': 'T5', '1620p12': 'T6', '1440p15': 'T5'}


# ---------------------------------------------------------------- parsing

def parse_info(text):
    """text of `mlvcrx CLIP --info` -> dict (missing fields absent)"""
    d = {}
    m = re.search(r'preset (\S+) \((\w+)\)', text)
    if m:
        d['preset'], d['preset_kind'] = m.group(1), m.group(2)
    m = re.search(r'^\s*frames\s+(\d+)\s+\(([\d.]+) fps, ([\d.]+) s\)', text, re.M)
    if m:
        d['frames'], d['fps'], d['seconds'] = int(m.group(1)), float(m.group(2)), float(m.group(3))
    # the "clip" line has the recorded size (the "size" line is the 14-bit container)
    m = re.search(r'^\s*clip\s.*?;\s*(\d+)x(\d+) (\d+)-bit( lossless)?', text, re.M)
    if m:
        d['w'], d['h'], d['bits'], d['ll'] = int(m.group(1)), int(m.group(2)), int(m.group(3)), bool(m.group(4))
    else:
        m = re.search(r'^\s*size\s+(\d+)x(\d+)', text, re.M)
        if m:
            d['w'], d['h'] = int(m.group(1)), int(m.group(2))
        m = re.search(r'^\s*format\s+(\d+)-bit(.*)', text, re.M)
        if m:
            d['bits'], d['ll'] = int(m.group(1)), 'lossless' in m.group(2)
    m = re.search(r'([\d.]+) MB average', text)
    if m:
        d['frame_mb'] = float(m.group(1))
    m = re.search(r'([\d.]+) MB/s needed', text)
    if m:
        d['need'] = float(m.group(1))
    m = re.search(r'^\s*file\s+([\d.]+) MB', text, re.M)
    if m:
        d['file_mb'] = float(m.group(1))
    return d


def parse_log(console):
    """CONSOLE.LOG text -> {clip basename without .MLV: take dict}, the newest take per file name.
    take: frames, mb, ms, mbs, writes [(bucket,count,MB/s)], buffer_full, user_stop, errors [lines],
    skips [lines], vd (the '4K movie: VD row' line), crx_us (list of encode-total us), complete"""
    import report
    takes = {}
    for boot in report.boots_of(console):
        lines = boot.splitlines()
        win_start = 0          # first line after the previous Take: line (the 4K VD line comes before "Starting")
        rec = None             # index of the last "Starting raw recording"
        file_ = None
        for i, ln in enumerate(lines):
            if 'Starting raw recording' in ln:
                rec = i
            elif ln.startswith('Take file:'):
                m = re.match(r'Take file: (\S+)', ln)
                file_ = re.split(r'[/\\]', m.group(1))[-1] if m else None
            elif ln.startswith('Take:'):
                m = re.match(r'Take: (\d+) frames, (\d+) MB written, write time (\d+) ms, (\d+) MB/s', ln)
                if file_ and m:
                    t = _take_from(lines[(rec if rec is not None else win_start):i], lines[win_start:i])
                    t.update(frames=int(m.group(1)), mb=int(m.group(2)), ms=int(m.group(3)),
                             mbs=int(m.group(4)), complete=True, writes=None)
                    if i + 1 < len(lines) and lines[i + 1].startswith('Writes:'):
                        t['writes'] = report.parse_writes(lines[i + 1])
                    takes[os.path.splitext(file_)[0].upper()] = t
                win_start, rec, file_ = i + 1, None, None
        if file_ and rec is not None:       # take file opened, no "Take:" line: died / log ends
            t = _take_from(lines[rec:], lines[win_start:])
            t.update(complete=False, writes=None)
            takes[os.path.splitext(file_)[0].upper()] = t
    return takes


def parse_og3(text):
    """ML/LOGS/OG3.TXT text -> the last "4K photo GO:" line (SensorMode, capture size, timer, fps,
    raw size), or None"""
    lines = [ln.strip() for ln in (text or '').splitlines() if ln.startswith('4K photo GO:')]
    return lines[-1] if lines else None


def og3_4k(line):
    """-> True if the OG3 line shows the 4K readout: SensorMode 12, or a raw/capture width > 4000"""
    if re.search(r'SensorMode\s+12\b', line):
        return True
    return any(int(w) > 4000 for w, _ in re.findall(r'(\d{3,5})x(\d{3,5})', line))


def _take_from(win, wide):
    t = dict(buffer_full=False, user_stop=False, errors=[], skips=[], vd=None, crx_us=[])
    for ln in win:
        low = ln.lower()
        if 'buffer full' in low and 'take' not in low[:5]:
            t['buffer_full'] = True
        elif 'Stopping raw recording' in ln:
            t['user_stop'] = True
        elif re.search(r'Compression error|CRX .*(error|timeout|fail)|timeout', ln) and not ln.startswith('Photo LV: memory'):
            t['errors'].append(ln.strip())
        elif re.search(r'\b(skipped|dropped)\b', low) and 'frame skip' not in low:
            t['skips'].append(ln.strip())
        m = re.match(r'CRX t\d+ f\d+ \d+B \(\d+%\) \d+/\d+/(\d+) us', ln)
        if m and int(m.group(1)) < 10 ** 8:
            t['crx_us'].append(int(m.group(1)))
    for ln in wide:
        if ln.startswith('4K movie: VD row 11'):
            t['vd'] = ln.strip()
    return t


# ---------------------------------------------------------------- judging

def writes_str(w):
    return ' '.join('%s:%d@%d' % (b, c, s) for b, c, s in w if c) if w else 'n/a'


def end_str(t):
    if t is None:
        return 'no log'
    if not t['complete']:
        return 'camera died / log ends'
    if t['errors']:
        return 'encoder error'
    if t['buffer_full']:
        return 'buffer full'
    if t['user_stop']:
        return 'stopped by you'
    return 'stopped'


def err_reason(errs):
    for e in errs:
        m = re.search(r'Compression error (-\d+)', e)
        if m and m.group(1) in ('-22', '-12'):
            return 'Compression error %s: width/input too big for the encoder' % m.group(1)
    return errs[0][:60] if errs else ''


def predicted(tid, info):
    """rescalc prediction for the test's own size -> (seconds or None = continuous)"""
    import rescalc
    s = TESTS[tid]
    try:
        return rescalc.take(s['w'], s['h'], s['fps'], '12L' if s['ll'] else '%dU' % s['bits'])[3]
    except Exception:
        return None


def judge(tid, info, take, fc, og3=None):
    """-> (status, reason, measured-text). info: parse_info dict, take: parse_log entry or None,
    fc: picture check dict (repeat, early_end, edges (t,b,l,r px), band, n) or None (not run),
    og3: the "4K photo GO:" line (T8 only) or None"""
    s = TESTS[tid]
    sec, fps = info.get('seconds', 0.0), info.get('fps', 0.0)
    need = info.get('need') or (info.get('frame_mb', 0) * fps)
    meas = '%dx%d %.2f fps %.1f s, needs %.0f MB/s' % (info.get('w', 0), info.get('h', 0), fps, sec, need)
    if take:
        meas += ', card %d MB/s, writes %s, end: %s' % (take.get('mbs', 0), writes_str(take.get('writes')), end_str(take))
    fails, checks, notes = [], [], []

    if (info.get('w'), info.get('h')) != (s['w'], s['h']):
        checks.append('clip is %dx%d, test asks %dx%d' % (info.get('w', 0), info.get('h', 0), s['w'], s['h']))
    if info.get('bits') and (info['bits'] != s['bits'] or info.get('ll') != s['ll']):
        checks.append('format %s-bit %s, test asks %d-bit %s' % (info['bits'], 'LL' if info.get('ll') else 'raw',
                                                               s['bits'], 'LL' if s['ll'] else 'raw'))
    if abs(fps - s['fps']) > 0.6:
        fails.append('fps %.2f, test asks %g' % (fps, s['fps']))
    if take is None:
        checks.append('no take found in CONSOLE.LOG')
    else:
        if not take['complete']:
            fails.append('camera died mid-take (no "Take:" line)')
        if take['errors']:
            fails.append(err_reason(take['errors']))
        if take['skips']:
            fails.append('dropped/skipped frames in log: ' + take['skips'][0][:50])
        if take.get('complete') and abs(take['frames'] - info.get('frames', take['frames'])) > 2:
            fails.append('log says %d frames, clip has %d: frames lost' % (take['frames'], info['frames']))
        if take['crx_us']:
            notes.append('encode max %.1f ms' % (max(take['crx_us']) / 1000.0))
    if fc is not None:
        if fc['repeat']:
            fails.append('picture repeats inside the frame')
        if fc['early_end']:
            fails.append('frame ends early (black rows, then next sensor frame)')
        t, b, l, r = fc['edges']
        meas += ', edges t%d b%d l%d r%d' % (t, b, l, r)
    else:
        checks.append('picture not checked')

    ended_ok = take is not None and take['complete'] and not take['errors'] and \
        (sec >= MIN_CONT_S or (take['user_stop'] and not take['buffer_full']))
    kind = s['kind']
    if kind == 'cont':
        if take and take['complete'] and not ended_ok:
            if take['buffer_full'] or not take['user_stop']:
                fails.append('not continuous: ended after %.1f s (%s)' % (sec, end_str(take)))
            else:
                checks.append('stopped by you after only %.1f s' % sec)
        elif ended_ok:
            notes.append('continuous (%.1f s, %s)' % (sec, end_str(take)))
    elif kind == 'dur':
        if take and take['complete'] and not take['errors']:
            pred = predicted(tid, info)
            notes.append('lasted %.1f s, ended: %s, rescalc says %s' % (
                sec, end_str(take), 'continuous' if pred is None else '~%d s' % pred))
    elif kind == 'buf':
        pred = predicted(tid, info)
        if take and take['complete'] and take['buffer_full'] and not take['errors']:
            eff = need - take['mbs'] if need > take['mbs'] else 0
            notes.append('buffer full after %.1f s (~%d MB buffer at %d MB/s), rescalc says %s' % (
                sec, int(sec * eff) if eff else 0, take['mbs'], '~%d s' % pred if pred else 'continuous'))
            if pred and not (0.6 * pred <= sec <= 1.6 * pred):
                checks.append('buffer lasted %.0f s, rescalc predicted ~%d s' % (sec, pred))
        elif ended_ok:
            notes.append('did not fill the buffer: %.1f s, rescalc says %s' % (sec, '~%d s' % pred if pred else 'continuous'))
        elif take and take['complete'] and not take['errors']:
            checks.append('stopped after %.1f s without buffer full: no buffer measurement' % sec)
    elif kind == 'movie':
        vd = take['vd'] if take else None
        if s.get('vd') is None:
            pass                     # Canon's own rate (24) or Canon's x2 frame (12): no VD row patch
        elif take and not vd:
            # older builds logged the slow-down only when the row was first patched (once per session)
            if abs(fps - s['fps']) <= 0.6:
                notes.append('clip runs %.2f fps (no VD log line for this take)' % fps)
            else:
                fails.append('log has no "4K movie: VD row 11" line and fps %.2f (slow-down not applied)' % fps)
        elif vd:
            if '(%d fps)' % s['vd'] not in vd or '->' not in vd:
                fails.append('VD line does not say %d fps: %s' % (s['vd'], vd[:60]))
            else:
                notes.append('VD line ok (%d fps)' % s['vd'])
        if fc is not None:
            t, b, l, r = fc['edges']
            if t or b or l or r:
                fails.append('dark band: top %d bottom %d left %d right %d px' % (t, b, l, r))
        if fc is not None and fc.get('pink'):
            n, tot = fc['pink']
            if n:
                fails.append('%d of %d frames pink (sensor slips a row; mlvcrx now repairs them)' % (n, tot))
            else:
                notes.append('no pink frames in %d' % tot)
        if sec and sec < 2:
            checks.append('very short clip (%.1f s)' % sec)
    elif kind == 'noband':
        if fc is not None:
            t, b, l, r = fc['edges']
            if b > 0 or fc['band']:
                fails.append('black band at the bottom (%d px dark edge%s)' % (
                    b, ', black rows %d..%d' % fc['band'] if fc['band'] else ''))
            else:
                notes.append('no black band')
    elif kind == 'photo4k':
        # FAIL only for a broken picture (repeat, early end, dark edges); everything else is CHECK
        pic = [f for f in fails if f.startswith('picture') or f.startswith('frame ends early')]
        if fc is not None and any(fc['edges']):
            t, b, l, r = fc['edges']
            pic.append('dark band: top %d bottom %d left %d right %d px' % (t, b, l, r))
        checks += [f for f in fails if f not in pic]
        fails = pic
        notes.append('ran %.1f s' % sec)
        if take and take.get('mbs'):
            notes.append('%d MB/s to card' % take['mbs'])
        if og3:
            meas += '\n%22s OG3:   %s' % ('', og3)
        if og3 is None:
            checks.append('no "4K photo GO:" line in ML/LOGS/OG3.TXT')
        elif og3_4k(og3):
            notes.append('4K readout confirmed by OG3 line')
        else:
            checks.append('OG3 line does not show SensorMode 12 or a width > 4000: 4K readout not confirmed')

    if fails:
        return 'FAIL', '; '.join(fails), meas
    if checks:
        return 'CHECK', '; '.join(checks + notes[:1]), meas
    return 'PASS', '; '.join(notes) or 'ok', meas


# ---------------------------------------------------------------- the card

def find_clips(mp):
    out = []
    for p in glob.glob(os.path.join(mp, 'DCIM', '*', '*')):
        if p.lower().endswith('.mlv'):
            try:
                out.append((os.stat(p).st_mtime, p))
            except OSError:
                pass
    return [p for _, p in sorted(out, reverse=True)]       # newest first


def clip_info(path):
    try:
        r = subprocess.run([MLVCRX, path, '--info'], capture_output=True, text=True, timeout=60)
    except (OSError, subprocess.TimeoutExpired):
        return {}
    return parse_info(r.stdout)


def picture_check(path, n=3):
    """a few frames through framecheck.py -> dict, or None if it can't be done"""
    try:
        import numpy as np
        import dualiso
        import framecheck
    except ImportError:
        return None
    d = tempfile.mkdtemp(prefix='tcheck_')
    try:
        subprocess.run([MLVCRX, path, '--dng', d, '--frames', str(n)], check=True, timeout=300,
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        fs = sorted(f for f in os.listdir(d) if f.lower().endswith('.dng'))
        if len(fs) < 1:
            return None
        frames = []
        for f in fs:
            a, info = dualiso.dng_read(os.path.join(d, f))
            frames.append(np.maximum(a.astype(np.float64) - info['black'], 0))
        found, edges, shifts, lines = framecheck.check_frames(frames)
    except Exception:
        return None
    finally:
        shutil.rmtree(d, ignore_errors=True)
    return fc_from(found, edges, shifts, len(frames))


def pink_count(path):
    """-> (frames with a slipped row = pink, frames) from a dry mlvcrx run, or None"""
    try:
        r = subprocess.run([MLVCRX, path, '/dev/null', '--no-fix'], capture_output=True, text=True, timeout=600)
    except (OSError, subprocess.TimeoutExpired):
        return None
    last = r.stderr.replace('\r', '\n').strip().splitlines()[-1:] or ['']
    m = re.search(r'(\d+) frames converted', last[0])
    if not m:
        return None
    p = re.search(r'(\d+) frames with pink parts', last[0])
    return (int(p.group(1)) if p else 0, int(m.group(1)))


def fc_from(found, edges, shifts, n):
    """framecheck.check_frames result -> fc dict (px). found: 3-tuple = repeat, 2-tuple = black band"""
    rep = found is not None and len(found) == 3
    band = found is not None and len(found) == 2
    return dict(repeat=rep, early_end=band, edges=tuple(e * 2 for e in edges), n=n,
                band=(found[0] * 2, found[1] * 2 + 1) if band else None)


def run(mp, frames=True, nframes=3):
    console = ''
    try:
        with open(os.path.join(mp, 'ML', 'LOGS', 'CONSOLE.LOG'), 'rb') as f:
            console = f.read().decode('latin-1')
    except OSError:
        pass
    takes = parse_log(console)
    og3 = None
    try:
        with open(os.path.join(mp, 'ML', 'LOGS', 'OG3.TXT'), 'rb') as f:
            og3 = parse_og3(f.read().decode('latin-1'))
    except OSError:
        pass
    found = {}                           # test -> [(path, info)] newest first
    from concurrent.futures import ThreadPoolExecutor
    clips = find_clips(mp)
    with ThreadPoolExecutor(8) as ex:
        infos = list(ex.map(clip_info, clips))
    for p, info in zip(clips, infos):
        t = info.get('preset', '')
        t = PRESET_TEST.get(t, t)
        if re.fullmatch(r'T[1-8]', t) and info.get('preset_kind') == 'TEST':
            found.setdefault(t, []).append((p, info))
    results = []
    for tid in sorted(TESTS):
        if tid not in found:
            results.append(dict(test=tid, clip=None, status='NONE', reason='not recorded yet', ask=TESTS[tid]['ask']))
            continue
        path, info = found[tid][0]
        name = os.path.splitext(os.path.basename(path))[0]
        fc = picture_check(path, nframes) if frames else None
        if fc is not None and TESTS[tid]['kind'] == 'movie':
            fc['pink'] = pink_count(path)
        status, reason, meas = judge(tid, info, takes.get(name.upper()), fc, og3)
        older = [os.path.basename(p) for p, _ in found[tid][1:]]
        results.append(dict(test=tid, clip=name, status=status, reason=reason, meas=meas,
                            ask=TESTS[tid]['ask'], older=older))
    return results


def render(results):
    out = []
    out.append('%-4s %-9s %-6s %s' % ('test', 'clip', 'result', 'asked / measured / why'))
    for r in results:
        if r['clip'] is None:
            out.append('%-4s %-9s %-6s %s' % (r['test'], '-', '-', 'not recorded yet   (' + r['ask'] + ')'))
            continue
        out.append('%-4s %-9s %-6s %s' % (r['test'], r['clip'], r['status'], r['reason']))
        out.append('%22s asked: %s' % ('', r['ask']))
        out.append('%22s got:   %s' % ('', r['meas']))
        if r['older']:
            out.append('%22s older clips of this test (ignored): %s' % ('', ', '.join(r['older'])))
    done = [r for r in results if r['clip']]
    out.append('')
    out.append('--- send this to Claude ---')
    cnt = {k: sum(1 for r in done if r['status'] == k) for k in ('PASS', 'FAIL', 'CHECK')}
    out.append('M50 tests: %d of %d recorded (%d PASS, %d FAIL, %d CHECK); not recorded: %s' % (
        len(done), len(TESTS), cnt['PASS'], cnt['FAIL'], cnt['CHECK'],
        ' '.join(r['test'] for r in results if not r['clip']) or 'none'))
    for r in done:
        out.append('%s %s %s: %s | %s' % (r['test'], r['clip'], r['status'], r['reason'], r['meas']))
    out.append('--- end ---')
    return '\n'.join(out)


# ---------------------------------------------------------------- self-test

FAKE_INFO = """  camera      Canon EOS M50
  clip        preset %(p)s (TEST); readout 1x1; %(w)dx%(h)d %(bits)d-bit %(kind)s; ISO Canon
  frames      %(n)d  (%(fps)s fps, %(s)s s)
  size        %(w)dx%(h)d, 14-bit, black 2047, white 16200
  format      %(bits)d-bit %(kind)s
  per frame   2.08 MB average, 2.35 MB largest  (38%% of 14-bit uncompressed)
  data rate   %(need)s MB/s needed at %(fps)s fps
  file        1053.3 MB
"""


def _info(p, w, h, bits, ll, n, fps, s, need):
    return parse_info(FAKE_INFO % dict(p=p, w=w, h=h, bits=bits, kind='lossless' if ll else 'uncompressed',
                                       n=n, fps=fps, s=s, need=need))


def _fc(repeat=False, early=False, edges=(0, 0, 0, 0), band=None):
    return dict(repeat=repeat, early_end=early, edges=edges, band=band, n=3)


def selftest():
    bad = []

    def expect(name, got, want):
        if got != want:
            bad.append('%s: got %r, want %r' % (name, got, want))

    i = parse_info(FAKE_INFO % dict(p='T1', w=3072, h=1168, bits=12, kind='lossless', n=480, fps='23.98', s='20.0', need='50.0'))
    expect('info preset', (i['preset'], i['preset_kind']), ('T1', 'TEST'))
    expect('info size', (i['w'], i['h'], i['bits'], i['ll']), (3072, 1168, 12, True))
    expect('info frames', (i['frames'], i['fps'], i['seconds'], i['need']), (480, 23.98, 20.0, 50.0))
    p60 = parse_info('  clip        preset 60p (SOFT); readout 3x5; 1920x490 12-bit lossless; ISO Canon\n')
    expect('info non-test preset', p60['preset_kind'], 'SOFT')

    log = """===== boot =====
4K movie: VD row 11 rate 2 = 9c4 -> bd2 (15 fps)
Starting raw recording...
Photo LV: zoom x5
CRX t1000 f48 2000000B (40%) 3000/4000/9000 us
REC key pressed.
Stopping raw recording...
Take file: B:/DCIM/100CANON/M01-0800.MLV gain 0 a2 temp 0->0
Take: 480 frames, 960 MB written, write time 16000 ms, 60 MB/s
Writes: <8MB 3 41, 8-16MB 10 55, 16-24MB 40 68, 24MB+ 12 79 (count MB/s)
Starting raw recording...
CRX buffer full
Compression error -22 at frame 1
Take file: B:/DCIM/100CANON/M01-0801.MLV gain 0 a2 temp 0->0
Take: 30 frames, 50 MB written, write time 900 ms, 55 MB/s
Starting raw recording...
CRX buffer full
Take file: B:/DCIM/100CANON/M01-0802.MLV gain 0 a2 temp 0->0
Take: 100 frames, 200 MB written, write time 4000 ms, 50 MB/s
===== boot =====
Starting raw recording...
Take file: B:/DCIM/100CANON/M01-0803.MLV gain 0 a2 temp 0->0
"""
    tk = parse_log(log)
    a = tk['M01-0800']
    expect('log take', (a['frames'], a['mbs'], a['user_stop'], a['buffer_full']), (480, 60, True, False))
    expect('log writes', a['writes'][3], ('24+', 12, 79))
    expect('log vd', bool(a['vd']) and '(15 fps)' in a['vd'], True)
    expect('log crx', a['crx_us'], [9000])
    expect('log error', tk['M01-0801']['errors'][0].startswith('Compression error -22'), True)
    expect('log buffer full', tk['M01-0802']['buffer_full'], True)
    expect('log died', tk['M01-0803']['complete'], False)
    expect('end_str', end_str(tk['M01-0802']), 'buffer full')

    t1 = _info('T1', 3072, 1168, 12, True, 480, 23.98, 20.0, 50.0)
    s, why, _ = judge('T1', t1, a, _fc())
    expect('T1 pass', s, 'PASS')
    short = _info('T1', 3072, 1168, 12, True, 100, 23.98, 4.2, 50.0)
    expect('T1 buffer full fail', judge('T1', short, tk['M01-0802'], _fc())[0], 'FAIL')
    expect('T1 repeat fail', judge('T1', t1, a, _fc(repeat=True))[0], 'FAIL')
    expect('T1 early end fail', judge('T1', t1, a, _fc(early=True, band=(1170, 1203)))[0], 'FAIL')
    expect('T1 no frames check', judge('T1', t1, a, None)[0], 'CHECK')
    expect('T1 no log', judge('T1', t1, None, _fc())[0], 'CHECK')
    expect('T1 died', judge('T1', t1, tk['M01-0803'], _fc())[0], 'FAIL')
    s, why, _ = judge('T3', _info('T3', 4024, 1168, 12, True, 30, 20.0, 1.5, 70.0), tk['M01-0801'], _fc())
    expect('T3 -22 fail', (s, 'width/input too big' in why), ('FAIL', True))
    s, why, _ = judge('T2', _info('T2', 4096, 1168, 12, True, 480, 15.0, 20.0, 50.0), a, _fc())
    expect('T2 wrong width (asks 4024)', (s, '4024' in why), ('CHECK', True))
    expect('T2 fps 24 fails', judge('T2', _info('T2', 4024, 1168, 12, True, 480, 23.98, 20.0, 50.0), a, _fc())[0], 'FAIL')
    expect('T2 pass', judge('T2', _info('T2', 4024, 1168, 12, True, 480, 15.0, 20.0, 50.0), a, _fc())[0], 'PASS')
    s, why, _ = judge('T4', _info('T4', 3520, 1168, 12, True, 100, 23.98, 4.2, 70.0), tk['M01-0802'], _fc())
    expect('T4 measures buffer', s in ('PASS', 'CHECK') and 'buffer full after 4.2 s' in why + ' ' + judge(
        'T4', _info('T4', 3520, 1168, 12, True, 100, 23.98, 4.2, 70.0), tk['M01-0802'], _fc())[1], True)
    t5 = _info('T5', 2560, 1440, 10, False, 480, 23.976, 10.0, 60.0)
    expect('T5 pass', judge('T5', t5, a, _fc())[0], 'PASS')
    expect('T5 dark band fail', judge('T5', t5, a, _fc(edges=(0, 40, 0, 0)))[0], 'FAIL')
    expect('T5 15 fps fails', judge('T5', _info('T5', 2560, 1440, 10, False, 480, 15.0, 10.0, 60.0), a, _fc())[0], 'FAIL')
    t6 = _info('T6', 2880, 1620, 10, False, 480, 11.988, 40.0, 60.0)
    pk = _fc(); pk['pink'] = (70, 140)
    expect('T6 pink fail', judge('T6', t6, a, pk)[0], 'FAIL')
    pk['pink'] = (0, 140)
    expect('T6 no pink pass', judge('T6', t6, a, pk)[0], 'PASS')
    expect('T6 no pink note', 'no pink frames' in judge('T6', t6, a, pk)[1], True)
    expect('preset name map', PRESET_TEST['1620p12'], 'T6')
    t7 = _info('T7', 1920, 490, 12, True, 480, 59.94, 10.0, 47.0)
    expect('T7 pass', judge('T7', t7, a, _fc())[0], 'PASS')
    expect('T7 band fail', judge('T7', t7, a, _fc(edges=(0, 30, 0, 0)))[0], 'FAIL')
    expect('T7 inner band fail', judge('T7', t7, a, _fc(early=True, band=(400, 420)))[0], 'FAIL')

    # T8: photo mode 4K readout, OG3.TXT "4K photo GO:" line
    og_text = ("4K photo GO: SensorMode 7, capture 2096x1392, timer 500 ms, 10.00 fps, raw 2096x1392\n"
               "4K photo GO: SensorMode 12, capture 4368x2202, timer 2000 ms, 23.98 fps, raw 4368x2202\n"
               "unrelated line\n")
    expect('og3 last line', parse_og3(og_text), '4K photo GO: SensorMode 12, capture 4368x2202, timer 2000 ms, '
           '23.98 fps, raw 4368x2202')
    expect('og3 none', parse_og3('nothing here\n'), None)
    expect('og3 sm12', og3_4k(parse_og3(og_text)), True)
    expect('og3 sm7 narrow', og3_4k(parse_og3(og_text.split('\n')[0])), False)
    expect('og3 wide raw only', og3_4k('4K photo GO: SensorMode 3, capture 4368x2202, timer 1 ms, 23.98 fps'), True)
    t8 = _info('T8', 2560, 1440, 12, True, 480, 23.98, 20.0, 60.0)
    s, why, meas = judge('T8', t8, a, _fc(), parse_og3(og_text))
    expect('T8 pass', (s, 'confirmed' in why, 'OG3:' in meas and 'SensorMode 12' in meas), ('PASS', True, True))
    expect('T8 no OG3 line', judge('T8', t8, a, _fc(), None)[0], 'CHECK')
    expect('T8 no SensorMode 12', judge('T8', t8, a, _fc(), 'x SensorMode 7, 2096x1392')[0], 'CHECK')
    expect('T8 fps 15 is CHECK', judge('T8', _info('T8', 2560, 1440, 12, True, 300, 15.0, 20.0, 60.0), a, _fc(),
                                       parse_og3(og_text))[0], 'CHECK')
    expect('T8 repeat is FAIL', judge('T8', t8, a, _fc(repeat=True), parse_og3(og_text))[0], 'FAIL')
    expect('T8 band is FAIL', judge('T8', t8, a, _fc(edges=(0, 0, 0, 30)), parse_og3(og_text))[0], 'FAIL')
    expect('T8 early end is FAIL', judge('T8', t8, a, _fc(early=True, band=(1000, 1100)), parse_og3(og_text))[0], 'FAIL')
    expect('T8 no frames check is CHECK', judge('T8', t8, a, None, parse_og3(og_text))[0], 'CHECK')

    rr = [dict(test='T1', clip='M01-0800', status='PASS', reason='ok', meas='m', ask='a', older=['M01-0700']),
          dict(test='T2', clip=None, status='NONE', reason='not recorded yet', ask='a')]
    txt = render(rr)
    expect('render', ('not recorded yet' in txt, 'older clips' in txt, '1 of 8 recorded' in txt), (True, True, True))
    for b in bad:
        print('FAIL ' + b)
    print('selftest %s' % ('FAILED' if bad else 'OK'))
    return 1 if bad else 0


def main():
    a = sys.argv[1:]
    if '--selftest' in a:
        return selftest()
    args = [x for x in a if not x.startswith('--')]
    n = 3
    if '--frames' in a:
        n = int(a[a.index('--frames') + 1])
        args = [x for x in args if x != str(n)]
    if not args:
        print(__doc__)
        return 1
    mp = args[0]
    if not os.path.isdir(os.path.join(mp, 'DCIM')):
        print('no DCIM folder in %s: not the camera card?' % mp)
        return 1
    print(render(run(mp, frames='--no-frames' not in a, nframes=n)))
    return 0


if __name__ == '__main__':
    sys.exit(main())
