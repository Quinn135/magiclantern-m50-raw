#!/bin/bash
# End-to-end checks of the mlvcrx modes on one real clip (any M50 MLV, lossless or not):
#   --info, MLV output (re-read by --info), --dng (tags via exiftool, decode via ImageMagick/LibRaw
#   if installed), --preview (frame count via ffprobe).
#   usage: tests/cli_test.sh /path/to/clip.MLV
set -u
CLIP="${1:?usage: $0 clip.MLV}"
HERE="$(cd "$(dirname "$0")/.." && pwd)"
BIN="$HERE/mlvcrx"
[ -x "$BIN" ] || make -s -C "$HERE"
T="$(mktemp -d)"; trap 'rm -rf "$T"' EXIT
fail=0
ok()   { echo "ok    $*"; }
bad()  { echo "FAIL  $*"; fail=1; }

N=12
info="$("$BIN" "$CLIP" --info)" || bad "--info exit code"
frames=$(echo "$info" | awk '/frames/{print $2; exit}')
[ "${frames:-0}" -gt 0 ] && ok "--info: $frames frames" || bad "--info: no frames"

"$BIN" "$CLIP" "$T/out.MLV" --frames $N >/dev/null 2>&1
out_frames=$("$BIN" "$T/out.MLV" --info | awk '/frames/{print $2; exit}')
out_fmt=$("$BIN" "$T/out.MLV" --info | awk '/format/{print $2; exit}')
[ "$out_frames" = "$N" ] && ok "MLV output: $out_frames frames" || bad "MLV output: $out_frames frames, want $N"
[ "$out_fmt" = "uncompressed" ] && ok "MLV output is uncompressed" || bad "MLV output format: $out_fmt"

"$BIN" "$CLIP" --dng "$T/dng" --frames 3 >/dev/null 2>&1
n=$(ls "$T/dng"/*.dng 2>/dev/null | wc -l)
[ "$n" = 3 ] && ok "--dng: 3 files" || bad "--dng: $n files"
first="$(ls "$T/dng"/*.dng | head -1)"
if command -v exiftool >/dev/null; then
    tags="$(exiftool -s -s -s -UniqueCameraModel -CFAPattern -FrameRate -ReelName "$first")"
    echo "$tags" | grep -q "Canon EOS M50" && echo "$tags" | grep -q "Red,Green" && ok "--dng tags: $(echo $tags | tr '\n' ' ')" || bad "--dng tags: $tags"
fi
if command -v magick >/dev/null; then
    magick "$first" -resize 64x "$T/x.png" 2>/dev/null && ok "--dng decodes with ImageMagick/LibRaw ($(magick identify -format '%wx%h' "$T/x.png"))" || bad "--dng: ImageMagick could not read it"
fi

if command -v ffmpeg >/dev/null; then
    "$BIN" "$CLIP" --preview "$T/p.mp4" --frames $N >/dev/null 2>&1
    pf=$(ffprobe -v error -count_frames -show_entries stream=nb_read_frames -of csv=p=0 "$T/p.mp4" 2>/dev/null)
    [ "$pf" = "$N" ] && ok "--preview: $pf frames" || bad "--preview: $pf frames, want $N"
fi
exit $fail
