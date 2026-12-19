#!/usr/bin/env python3
"""Summarize an M50 Magic Lantern test session from the card's logs.

    report.py CARD_MOUNTPOINT [--boots N] [--stops]

Reads ML/LOGS/CONSOLE.LOG (appended across boots), the crash logs in the card root,
ML/LOGS/X1CROP.TXT (rawdump readout hooks) and ML/LOGS/ISOFIND.TXT (ISO register finder),
and prints, for the last N boots: each take and how it ended, readout / fps changes,
sensor gain and high-fps test activity. Read only: nothing on the card is changed.
--stops: also measure each take's raw brightness (rawstats.py) and print the stops between
takes shot at different ML gain levels, against the lowest level (needs mlvcrx).
"""
import os
import re
import sys
from collections import Counter, OrderedDict


def read(path):
    try:
        with open(path, 'rb') as f:
            return f.read().decode('latin-1')
    except OSError:
        return None


def boots_of(console):
    parts = re.split(r'^===== boot =====\s*$', console, flags=re.M)
    return [p for p in parts if p.strip()]


WRITE_BUCKETS = ['<8', '8-16', '16-24', '24+']


def parse_writes(ln):
    """'Writes: <8MB 3 41, 8-16MB 10 55, 16-24MB 40 68, 24MB+ 12 79 (count MB/s)'
    -> [(label, count, MB/s)] for the 4 buckets, or None if it does not parse"""
    m = re.findall(r'(?:<8|8-16|16-24|24)MB\+? (\d+) (\d+)', ln)
    if len(m) != 4:
        return None
    return [(WRITE_BUCKETS[i], int(c), int(sp)) for i, (c, sp) in enumerate(m)]


def writes_text(w):
    parts = ['%s MB x%d at %d MB/s' % (b, c, sp) for b, c, sp in w if c > 0]
    return 'card speed by write size: ' + ', '.join(parts) if parts else None


def takes_in(boot_text, last_boot):
    """Yield dicts for each recording attempt in one boot's log."""
    lines = boot_text.splitlines()
    take = None
    out = []
    done = None                 # the take whose "Take:" line was just seen (its "Writes:" line follows)
    for ln in lines:
        if ln.startswith('Writes:') and done is not None:
            done['writes'] = parse_writes(ln)
            done = None
            continue
        if not ln.startswith('Take:'):
            done = None
        if 'Starting raw recording' in ln:
            take = {'buffer_full': False, 'user_stop': False, 'summary': None, 'mode': None, 'notes': [],
                    'pauses': []}
        elif take is None:
            continue
        elif ln.startswith('CRX write ') and ' ms, free slots' in ln:
            m = re.match(r'CRX write (\d+): \d+ frames, \d+ KB, (\d+) ms', ln)
            if m and int(m.group(1)) > 1:            # the first write is always logged
                take['pauses'].append(int(m.group(2)))
        elif 'CRX buffer full' in ln or 'buffer full' in ln.lower() and 'CRX' not in ln and 'Take' not in ln:
            take['buffer_full'] = True
        elif 'Stopping raw recording' in ln:
            take['user_stop'] = True
        elif ln.startswith('Photo LV: zoom'):
            take['mode'] = ln[len('Photo LV: '):].split(', seq')[0]
        elif 'EDMAC still busy' in ln or 'Compression error' in ln or 'LV RAW settings changed' in ln:
            take['notes'].append(ln.strip())
        elif ln.startswith('Take file:'):
            m = re.match(r'Take file: (\S+) gain (\d+) a(\d+)(?: temp (-?\d+)->(-?\d+))?', ln)
            if m:
                take['file'] = re.split(r'[/\\]', m.group(1))[-1]
                take['gain'] = (int(m.group(2)), int(m.group(3)))
                if m.group(4):
                    take['temp'] = (int(m.group(4)), int(m.group(5)))
        elif ln.startswith('Take:'):
            take['summary'] = ln.strip()
            out.append(take)
            done = take
            take = None
    if take is not None:
        # recording started and the boot ended before "Take:": the camera died mid-take
        # (or the log simply ends here, in the newest boot)
        take['died'] = not last_boot
        take['open'] = last_boot
        out.append(take)
    return out


GAIN_NAMES = {0: 'Canon gain', 8: 'Dual ISO probe', 9: 'Dual ISO 100/800', 10: 'Dual ISO 100/1600',
              11: 'Dual ISO 200/1600'}


def gain_name(g):
    if not g:
        return ''
    v, a = g
    if 1 <= v <= 7:
        return '~ISO %d' % (100 << (v - 1))
    if v == 12:
        return 'ML auto ~ISO %d' % (100 << a)
    return GAIN_NAMES.get(v, 'gain %d' % v)


def gain_level(g):
    """analog level 0..6 of a plain (non-dual) ML gain, else None"""
    if not g:
        return None
    v, a = g
    if 1 <= v <= 7:
        return v - 1
    if v == 12:
        return a
    return None


def ending(t):
    if t.get('died'):
        return 'CAMERA DIED mid-take'
    if t.get('open'):
        return 'still running when the log ends'
    if t['buffer_full']:
        return 'buffer full (card too slow)'
    if t['user_stop']:
        return 'you stopped it'
    return 'stopped'


def touch_section(text):
    """taps logged by the panel build: which logged words behave like x / y coordinates?"""
    rx = re.compile(r'touch 0x(7f|80|81) arg (\w+) obj (\w+)(?:: ((?:\w+ ?){8}))?')
    taps = []
    for l in text.splitlines():
        m = rx.search(l)
        if m:
            words = [int(x, 16) for x in m.group(4).split()] if m.group(4) else []
            taps.append((m.group(1), int(m.group(2), 16), int(m.group(3), 16), words))
    cb = [tuple(int(x) for x in m.groups()) for m in re.finditer(r'touchcb #\d+: (-?\d+) (-?\d+) (-?\d+) (-?\d+)', text)]
    wrapped = re.findall(r'Touch: callback (\w+) at (\w+) wrapped', text)
    if not taps and not cb and not wrapped:
        return
    print('\n== Touch log (%d events)' % len(taps))
    if wrapped:
        print('   Canon callback %s at %s wrapped (%d times)' % (wrapped[0][0], wrapped[0][1], len(wrapped)))
    if cb:
        xs = [c[0] for c in cb]; ys = [c[1] for c in cb]
        print('   callback values (x, y, touch, id?): x %d..%d, y %d..%d over %d notes; %s' % (
            min(xs), max(xs), min(ys), max(ys), len(cb),
            'look like 720x480 screen coordinates: taps on the panel should work'
            if max(xs) < 720 and max(ys) < 480 and max(xs) > 100 else
            'NOT 720x480: the next build needs a scale (send this)'))
        for c in cb[:6]:
            print('     %d %d %d %d' % c)
    downs = [t for t in taps if t[0] == '7f']
    print('   down %d, move %d, up %d; obj pointers: %s' % (
        len(downs), sum(t[0] == '81' for t in taps), sum(t[0] == '80' for t in taps),
        ', '.join(sorted({'%x' % t[2] for t in taps})[:4])))
    rows = [t[3] for t in downs if len(t[3]) == 8]
    if len(rows) < 2:
        print('   (need 2+ logged taps with memory words)')
        return
    for i in range(8):
        vals = [r[i] for r in rows]
        lo16 = [v & 0xffff for v in vals]
        hi16 = [v >> 16 for v in vals]
        for name, vs in (('word %d' % i, vals), ('word %d low16' % i, lo16), ('word %d high16' % i, hi16)):
            if len(set(vs)) > 1 and max(vs) < 4096:
                print('   %-15s varies between taps: %s  <- coordinate candidate (screen 720x480 or panel units)' %
                      (name, ' '.join(str(v) for v in vs[:10])))
    for t in downs[:6]:
        print('   down: arg %x obj %x  %s' % (t[1], t[2], ' '.join('%x' % w for w in t[3])))


def probe_section(mp, takes):
    """run dualiso_probe.py on the newest Dual ISO probe take, if any"""
    probes = [t for t in takes if t.get('gain') and t['gain'][0] == 8 and t.get('file')]
    if not probes:
        return
    p = os.path.join(mp, 'DCIM', '100CANON', probes[-1]['file'])
    if not os.path.exists(p):
        return
    print('\n== Dual ISO probe: %s' % probes[-1]['file'])
    import subprocess
    out = subprocess.run([sys.executable, os.path.join(os.path.dirname(os.path.abspath(__file__)), 'dualiso_probe.py'), p],
                         capture_output=True, text=True)
    txt = out.stdout.strip().splitlines()
    i = next((k for k, l in enumerate(txt) if l.startswith('Verdict')), None)
    for l in (txt[i:] if i is not None else txt[-12:]):
        print('   ' + l)


def stops_section(mp, takes):
    """raw brightness per ML gain level; the stops between levels = what one level really is"""
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    import rawstats
    print('\n== Brightness per ML gain level (rawstats, centre of frame 0)')
    dcim = os.path.join(mp, 'DCIM', '100CANON')
    rows = []
    for t in takes:
        lv = gain_level(t.get('gain'))
        f = t.get('file')
        if lv is None or not f:
            continue
        p = os.path.join(dcim, f)
        if not os.path.exists(p):
            continue
        try:
            ch, gmean, clip, black, white, shape = rawstats.stats(p, 0)
        except Exception as e:  # noqa: BLE001 - report and go on
            print('   %s: %s' % (f, e))
            continue
        rows.append((lv, f, gmean, clip))
    if not rows:
        print('   no takes with a plain ML gain level found (record a few at different ~ISO levels)')
        return
    rows.sort()
    base = rows[0]
    for lv, f, g, clip in rows:
        exp = lv - base[0]
        got = __import__('math').log2(max(g, 1e-3) / max(base[2], 1e-3))
        print('   %-14s ~ISO %-5d green mean %8.1f  clipped %5.2f%%  %+.2f stops (expected %+d)%s' %
              (f, 100 << lv, g, clip, got, exp, '  <- clipped: not comparable' if clip > 1 else ''))
    print('   (only meaningful if nothing else changed between the takes: same scene, light, shutter, aperture)')


P_LISTS = 0x405fccac      # *(0xeedc + 0x18): RAM copy of the sensor list block (ROM 0xe19e0cac)


def list_name(addr, kind):
    """name a sensor list address from the send log (offsets: RE-NOTES.md, send log 2026-12-01)"""
    o = addr - P_LISTS
    if kind == 'DMA':
        r = addr - (P_LISTS - 0xcac)                 # offset in the 0xe19e0000 block
        return {0x13d0: 'setup 3x3 (DMA order)', 0x21c8: 'setup photo (DMA order)',
                0x0c54: 'setup full-res'}.get(r, 'setup @%x' % r)
    if 0x2314 <= o < 0x2314 + 8 * 0x180 and (o - 0x2314) % 0x180 == 0:
        k = (o - 0x2314) // 0x180
        return 'vsync list %d (%s)' % (k, {0: 'movie 3x3', 1: 'photo', 6: '4K', 7: '5x'}.get(k, 'SM%d' % (k + 6)))
    if 0x2f14 <= o < 0x2f14 + 14 * 0x6c and (o - 0x2f14) % 0x6c == 0:
        return 'accum %d' % ((o - 0x2f14) // 0x6c)
    if o == 0x3d14:
        return 'window (per frame)'
    if 0x33b8 <= o < 0x33b8 + 14 * 32 and (o - 0x33b8) % 32 == 0:
        return 'mode list %d (0x33b8)' % ((o - 0x33b8) // 32)
    if 0x3594 <= o < 0x3754:
        return 'mode list 0x3594+%x' % (o - 0x3594)
    if 0x3754 <= o < 0x3800:
        return 'mode list 0x%x' % o
    if 0 <= o < 0x8000:
        return 'P+0x%x' % o
    return '%x' % addr


def sendlog_section(logs):
    t = read(os.path.join(logs, 'SENDLOG.TXT'))
    if not t:
        return
    print('\n== Sensor send log (SENDLOG.TXT): what Canon sent to the sensor, per write')
    blocks = re.split(r'(?m)^=== write at ', t)
    for b in blocks[1:]:
        lines = b.splitlines()
        hdr = re.match(r'(\d+) ms: SensorMode (\d+) ctrl seq (\d+) rate (\d+) \| movie (\d) lv (\d) dispsize (\d+) raw (\d+x\d+)', lines[0])
        if hdr:
            print('-- SensorMode %s (seq %s/%s, %s, raw %s, zoom x%s)' % (hdr.group(2), hdr.group(3), hdr.group(4),
                  'movie' if hdr.group(5) == '1' else 'photo', hdr.group(8), hdr.group(7)))
        entries = []
        for l in lines[1:]:
            m = re.match(r'(\d+) (PIO|DMA) lr (\w+) list (\w+) arg (\w+) len (\d+) w0 (\w+)(?: x(\d+))? \|(.*)', l)
            if m:
                entries.append((list_name(int(m.group(4), 16), m.group(2)), int(m.group(8) or 1), m.group(9).strip()))
        total = OrderedDict()
        for name, reps, regs in entries:
            total[name] = total.get(name, 0) + reps
        periodic = OrderedDict((k, v) for k, v in total.items() if v >= 4)
        shown = set()
        for name, reps, regs in entries:
            if name in periodic:
                if name in shown:
                    continue
                shown.add(name)
                print('   %-28s %s   [per frame, x%d]' % (name, regs[:110], periodic[name]))
            else:
                print('   %-28s %s' % (name, regs[:120]))
    og = read(os.path.join(logs, 'OG3.TXT'))
    for key, title in (('T5', 'Tall 5x'), ('S1', 'Short 1x')):
        if og and ('=== %s ARM' % key) in og:
            print('\n== Last %s arm (OG3.TXT)' % title)
            for l in (('=== %s ARM' % key) + og.rsplit('=== %s ARM' % key, 1)[1]).splitlines():
                if l.startswith(('=== %s' % key, '%s ' % key)):
                    print('   ' + l[:170])
    if og:
        last = og.rsplit('=== OGP ARM', 1)
        if len(last) == 2:
            print('\n== Last Open Gate 3x3 arm (OG3.TXT)')
            for l in ('=== OGP ARM' + last[1]).splitlines():
                if l.startswith(('=== OGP', 'step', 'ARMED', 'after LV', 'capture', 'TG b8', 'go', 'arm abort', 'rows')):
                    print('   ' + l[:160])


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 1
    mp = sys.argv[1]
    nboots = 8
    if '--boots' in sys.argv:
        nboots = int(sys.argv[sys.argv.index('--boots') + 1])
    logs = os.path.join(mp, 'ML', 'LOGS')

    print('== Crash logs (card root)')
    crashes = sorted(f for f in os.listdir(mp) if re.match(r'(CRASH|ASSERT)\d+\.LOG$', f, re.I))
    if not crashes:
        print('   none')
    for f in crashes:
        t = read(os.path.join(mp, f)) or ''
        first = ' / '.join(l.strip() for l in t.splitlines()[:2] if l.strip())
        built = re.search(r'Built on (\S+ \S+)', t)
        print('   %-12s %s  [build %s]' % (f, first[:110], built.group(1) if built else '?'))

    console = read(os.path.join(logs, 'CONSOLE.LOG'))
    if console is None:
        print('\nno ML/LOGS/CONSOLE.LOG')
        return 0
    boots = boots_of(console)
    sel = boots[-nboots:]
    print('\n== Last %d of %d boots in CONSOLE.LOG' % (len(sel), len(boots)))
    for bi, b in enumerate(sel):
        last = (bi == len(sel) - 1)
        takes = takes_in(b, last)
        hooks = [l.strip() for l in b.splitlines() if l.startswith('Sensor gain') or 'hook' in l.lower() and 'Sensor' in l]
        readouts = OrderedDict()
        for l in b.splitlines():
            m = re.match(r'Readout: movie=(\d) SensorMode (\d+) seq (\d+) rate (\d+)(?: \(TG \d+/\d+\))? timer A \w+ B (\w+) -> ([\d.]+) fps, raw (\d+x\d+), zoom x(\d+)', l)
            if m:
                key = ('movie' if m.group(1) == '1' else 'photo', m.group(2), m.group(3), m.group(4), m.group(7), m.group(8))
                fps = float(m.group(6))
                readouts.setdefault(key, []).append(fps)
        label = 'boot -%d' % (len(sel) - 1 - bi) if not last else 'newest boot'
        print('\n-- %s: %d take(s)' % (label, len(takes)))
        for i, t in enumerate(takes, 1):
            s = t['summary'] or 'no "Take:" line'
            extra = ''
            if t.get('file'):
                extra = '  [%s%s%s]' % (t['file'], (', ' + gain_name(t.get('gain'))) if gain_name(t.get('gain')) else '',
                                       (', temp %d->%d' % t['temp']) if t.get('temp') else '')
            print('   take %d: %s%s' % (i, s, extra))
            print('           -> %s%s' % (ending(t), ('; ' + t['mode']) if t['mode'] else ''))
            if t.get('writes') and writes_text(t['writes']):
                print('           %s' % writes_text(t['writes']))
            for n in t['notes'][:3]:
                print('           note: %s' % n)
            if t.get('pauses'):
                p = t['pauses']
                print('           card pauses: %d slow writes, longest %d ms, %.1f s in all' %
                      (len(p), max(p), sum(p) / 1000.0))
        if readouts:
            print('   readouts seen:')
            for k, v in readouts.items():
                print('     %s SM%s seq %s rate %s raw %s x%s: %.2f fps' % (k[0], k[1], k[2], k[3], k[4], k[5], max(v, key=v.count)))
        for h in hooks[:8]:
            print('   %s' % h)

    if '--stops' in sys.argv:
        all_takes = [t for b in sel for t in takes_in(b, False)]
        stops_section(mp, all_takes)
        probe_section(mp, all_takes)
    touch_section('\n'.join(sel))

    speeds = []
    for b in sel:
        for m in re.finditer(r'Take: (\d+) frames, (\d+) MB written, write time (\d+) ms, (\d+) MB/s', b):
            if int(m.group(2)) >= 100 and int(m.group(3)) > 0:
                speeds.append(int(m.group(4)))
    if speeds:
        speeds.sort()
        print('\n== Card write speed (takes of 100 MB+): %d..%d MB/s, median %d' %
              (speeds[0], speeds[-1], speeds[len(speeds) // 2]))
        print('   Presets that need more than ~%d MB/s will fill the buffer; lossless 1080p needs ~39.' %
              int(speeds[len(speeds) // 2] * 0.9))

    tot = OrderedDict((b, [0, 0]) for b in WRITE_BUCKETS)       # bucket -> [writes, writes * MB/s]
    for b in sel:
        for t in takes_in(b, False):
            for lab, c, sp in (t.get('writes') or []):
                tot[lab][0] += c
                tot[lab][1] += c * sp
    if any(v[0] for v in tot.values()):
        print('\n== Card speed by write size, all takes shown (count-weighted mean)')
        for lab, (c, w) in tot.items():
            if c:
                print('   %6s MB: %4d writes at %d MB/s' % (lab, c, round(w / float(c))))

    x1 = read(os.path.join(logs, 'X1CROP.TXT'))
    if x1:
        print('\n== Readout hook log (X1CROP.TXT)')
        hfr = x1.count('-> HFR seq 6') + x1.count('-> HFR readout')
        sw = x1.count('SWAPPED to 5x')
        print('   frames handed the HFR readout: %d, frames swapped to 5x: %d' % (hfr, sw))
        for l in x1.splitlines():
            if l.startswith(('===', 'raw now', 'swap ', 'HFR readout', 'arm abort')):
                print('   ' + l[:150])

    iso = read(os.path.join(logs, 'ISOFIND.TXT'))
    if iso:
        print('\n== ISO finder runs (gain register 0x2d)')
        runs = iso.split('=== ISO finder')[1:]
        for ri, r in enumerate(runs, 1):
            steps = re.findall(r'CMOS reg 2d\): (\w+) -> (\w+)', r)
            levels = [int(steps[0][0], 16) >> 16 & 0xf] if steps else []
            levels += [int(b, 16) >> 16 & 0xf for a, b in steps]
            print('   run %d: levels %s' % (ri, ' '.join(map(str, levels)) or '(no change)'))
    sendlog_section(logs)
    return 0


if __name__ == '__main__':
    sys.exit(main())
