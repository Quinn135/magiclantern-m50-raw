#!/bin/bash
# Self-tests of the M50 PC tools, no camera or card needed (a sample MLV makes them fuller).
#
#   contrib/m50/tests/run_all.sh [sample.MLV]
#
# Builds a fake card in a temp dir (CONSOLE.LOG with takes, gains, touches; clips; settings) and
# runs report, doctor, Dual ISO merge / check / preview, the probe analyzer, memcheck, card.sh
# syntax and, with a sample clip, the mlvcrx CLI tests. Prints ok / FAIL per check.
set -u
HERE="$(cd "$(dirname "$0")/.." && pwd)"
CLIP="${1:-}"
T="$(mktemp -d)"; trap 'rm -rf "$T"' EXIT
fail=0
ok()  { echo "ok    $*"; }
bad() { echo "FAIL  $*"; fail=1; }
py() { python3 -I "$@"; }

bash -n "$HERE/card.sh" && ok "card.sh syntax" || bad "card.sh syntax"
for f in "$HERE"/*.py; do python3 -c "import ast,sys; ast.parse(open(sys.argv[1]).read())" "$f" \
    && ok "parses: $(basename "$f")" || bad "parses: $(basename "$f")"; done

out="$(py "$HERE/dualiso_probe.py" --selftest)"
echo "$out" | grep -q "C+D splits the rows cleanly" && ok "probe analyzer selftest" || bad "probe analyzer selftest"

py "$HERE/framecheck.py" --selftest | grep -q "selftest OK" && ok "framecheck selftest" || bad "framecheck selftest"
py "$HERE/testcheck.py" --selftest | grep -q "selftest OK" && ok "testcheck selftest (T1..T8 parsing and pass/fail)" || bad "testcheck selftest"
py "$HERE/stack.py" --selftest | grep -q "selftest OK" && ok "night stack selftest (alignment, noise, moving object)" || bad "night stack selftest"
"$HERE/memcheck.sh" >/dev/null 2>&1 && ok "memcheck: current build boots by the numbers" || bad "memcheck (no build, or too tight)"

# fake card
C="$T/card"; mkdir -p "$C/ML/LOGS" "$C/ML/SETTINGS" "$C/DCIM/100CANON"
cat > "$C/ML/LOGS/CONSOLE.LOG" <<'EOF'
===== boot =====
Sensor gain: level 2d digits 1111 (Canon had 3), table patched (0), companions set, SensorMode 7
Touch: callback e0abc123 at 9a0018 wrapped
Starting raw recording...
Take file: B:/DCIM/100CANON/M30-0001.MLV gain 2 a2 temp 140->152
Take: 100 frames, 50 MB written, write time 1000 ms, 50 MB/s
Writes: <8MB 3 41, 8-16MB 10 55, 16-24MB 40 68, 24MB+ 12 79 (count MB/s)
touch 0x7f arg 0 obj 8a1230: 1 2c4 1a0 0 0 7 0 0
touchcb #3: 700 410 1 0 (5 ms ago)
touch 0x7f arg 0 obj 8a1230: 1 40 30 0 0 7 0 0
touchcb #5: 60 40 1 0 (4 ms ago)
===== boot =====
Starting raw recording...
EOF
printf 'raw.video.enabled = 1\nraw.photo.lv.vdfix = 1\n' > "$C/ML/SETTINGS/mlv_lite.cfg"
cat > "$C/ML/LOGS/SENDLOG.TXT" <<'EOF'
=== SEND LOG hooks: err 0, literal 8ba24, pio code now f002f8df, dma code now f000f8df
=== write at 1000 ms: SensorMode 7 ctrl seq 1 rate 0 | movie 0 lv 1 dispsize 1 raw 2096x838 | entries 0..4
900 DMA lr e08250a7 list 405fe1c8 arg 374 len 442 w0 0 x1 | 28=418c0
901 PIO lr e0834919 list 405ff140 arg 405fce2c len 91 w0 a004200 x1 | 64=222203 65=202502 93=199
950 PIO lr e0834cfd list 405ffd70 arg 2f14 len 22 w0 a400419 x40 | 2d=66663 68=e7f5 93=199
950 PIO lr e0834d0f list 406009c0 arg 3d14 len 8 w0 104001cc x40 | 41=1cc 46=249
EOF
rep="$(py "$HERE/report.py" "$C")"
echo "$rep" | grep -q "M30-0001.MLV, ~ISO 200, temp 140->152" && ok "report: take file, ISO, temp" || bad "report: take line"
echo "$rep" | grep -q "card speed by write size: <8 MB x3 at 41 MB/s, 8-16 MB x10 at 55 MB/s, 16-24 MB x40 at 68 MB/s, 24+ MB x12 at 79 MB/s" && ok "report: Writes line per take" || bad "report: Writes line"
echo "$rep" | grep -q "24+ MB:   12 writes at 79 MB/s" && ok "report: Writes summary" || bad "report: Writes summary"
echo "$rep" | grep -q "CAMERA DIED\|still running" && ok "report: open take at log end" || bad "report: open take"
echo "$rep" | grep -q "look like 720x480 screen coordinates" && ok "report: touch analysis" || bad "report: touch analysis"
echo "$rep" | grep -q "vsync list 1 (photo)" && echo "$rep" | grep -q "per frame, x40" && ok "report: send log summary" || bad "report: send log summary"
doc="$(py "$HERE/doctor.py" "$C")"
echo "$doc" | grep -q "VD fix is ON" && ok "doctor: risky setting" || bad "doctor: risky setting"
echo "$doc" | grep -q "No autoexec.bin" && ok "doctor: no autoexec" || bad "doctor: no autoexec"

if [ -n "$CLIP" ] && [ -f "$CLIP" ]; then
    make -s -C "$HERE/mlvcrx" >/dev/null
    mkdir -p "$T/dng"
    "$HERE/mlvcrx/mlvcrx" "$CLIP" --dng "$T/dng" --frames 1 >/dev/null 2>&1
    d="$(ls "$T"/dng/*.dng 2>/dev/null | head -1)"
    if [ -n "$d" ]; then
        so="$(py "$HERE/dualiso.py" --selftest "$d")"
        echo "$so" | grep -q "DNG round trip: data same" && ok "dualiso: DNG round trip" || bad "dualiso: round trip"
        echo "$so" | grep -q "ratio [78]\.[0-9]* (3\.0[0-9] stops)\|ratio 8\.0" && ok "dualiso: ratio found" || bad "dualiso: ratio"
        py "$HERE/dualiso.py" --check "$d" >/dev/null && bad "dualiso: normal frame flagged as Dual ISO" || ok "dualiso: normal frame not Dual ISO"
        # synthetic dual clip -> merge in place -> no longer dual -> preview
        mkdir -p "$T/dual"
        py - "$HERE" "$d" "$T/dual" <<'EOF'
import sys, numpy as np
sys.path.insert(0, sys.argv[1]); import dualiso
a, i = dualiso.dng_read(sys.argv[2]); s = a.astype(float) - i['black']
hi = (np.arange(a.shape[0]) % 8) >= 4      # M50: 4 low + 4 high rows (probe M01-0211)
f = np.clip(np.where(hi[:, None], s * 8, s), 0, i['white'] - i['black']) + i['black']
for n in range(2): dualiso.dng_write('%s/c_%06d.dng' % (sys.argv[3], n), dict(i), f.astype(np.uint16), i['white'])
EOF
        py "$HERE/dualiso.py" --check "$T/dual/c_000000.dng" >/dev/null && ok "dualiso: synthetic dual detected" || bad "dualiso: synthetic dual"
        py "$HERE/dualiso.py" "$T/dual" --inplace >/dev/null && ok "dualiso: merge" || bad "dualiso: merge"
        py "$HERE/dualiso.py" --check "$T/dual/c_000000.dng" >/dev/null && bad "dualiso: merged frame still dual" || ok "dualiso: merged frame is normal"
        if command -v ffmpeg >/dev/null; then
            py "$HERE/dualiso.py" --preview "$T/dual" "$T/p.mp4" >/dev/null && [ -s "$T/p.mp4" ] && ok "dualiso: preview" || bad "dualiso: preview"
        fi
    else
        bad "mlvcrx wrote no DNG from $CLIP"
    fi
    "$HERE/mlvcrx/mlvcrx" "$CLIP" --info | grep -q "exposure" && ok "mlvcrx --info exposure line" || bad "mlvcrx --info exposure"
else
    echo "skip  Dual ISO / mlvcrx checks (give a sample .MLV)"
fi

[ $fail = 0 ] && echo "all passed" || echo "SOME FAILED"
exit $fail
