#!/bin/bash
# Convert the latest clips in a folder (e.g. the card's DCIM/100CANON) into OUT_DIR.
#   ./convert_all.sh <folder with .MLV> <output folder> [--dng | --preview] [--all] [--again] [mlvcrx options]
#
# Which clips: by default only the LATEST SESSION: the newest clip and the ones before it
# with no gap of more than 90 minutes between clips. Clips converted before (listed in
# OUT_DIR/.done) are skipped even if you deleted the output since. Empty takes are skipped.
#   --all     every clip on the card (still skipping ones already done)
#   --again   ignore OUT_DIR/.done (redo clips whose output you deleted)
#
# Output:
#   default    one .MLV per clip, for MLV App (lossless clips decoded, zero pixels filled)
#   --dng      one CinemaDNG folder per clip (OUT_DIR/<clip>/...), for DaVinci Resolve
#   --preview  one quick H.264 .mp4 per clip, for skimming (needs ffmpeg)
# Originals are never modified.
set -e
if [ $# -lt 2 ]; then
    echo "usage: $0 <src dir> <out dir> [--dng | --preview] [--all] [--again] [mlvcrx options]"
    exit 1
fi
SRC="$1"; OUT="$2"; shift 2
DNG=0; PREVIEW=0; ALL=0; AGAIN=0
GAP=$((90 * 60))
EXTRA=()
for a in "$@"; do
    case "$a" in
        --dng) DNG=1 ;;
        --preview) PREVIEW=1 ;;
        --all) ALL=1 ;;
        --again) AGAIN=1 ;;
        *) EXTRA+=("$a") ;;
    esac
done
HERE="$(cd "$(dirname "$0")" && pwd)"
[ -x "$HERE/mlvcrx" ] || make -C "$HERE" >/dev/null
mkdir -p "$OUT"
[ "$(realpath "$SRC")" != "$(realpath "$OUT")" ] || { echo "output folder must differ from the source"; exit 1; }
DONE="$OUT/.done"
touch "$DONE"

# non-empty clips, newest first, as "mtime path"
shopt -s nullglob nocaseglob
list=()
for f in "$SRC"/*.mlv; do
    [ "$(stat -L -c %s "$f")" -ge 4096 ] || continue
    list+=("$(stat -L -c %Y "$f") $f")
done
[ ${#list[@]} -gt 0 ] || { echo "no clips in $SRC"; exit 0; }
mapfile -t sorted < <(printf '%s\n' "${list[@]}" | sort -rn)

# pick the latest session: walk back from the newest clip until a gap > GAP
pick=()
prev=""
for line in "${sorted[@]}"; do
    t="${line%% *}"; f="${line#* }"
    if [ $ALL = 0 ] && [ -n "$prev" ] && [ $((prev - t)) -gt $GAP ]; then break; fi
    pick+=("$f"); prev="$t"
done
first_t="${prev}"
echo "${#pick[@]} of ${#sorted[@]} clips $([ $ALL = 1 ] && echo "(--all)" || echo "in the latest session, since $(date -d @"$first_t" '+%b %d %H:%M')")"

n_done=0; n_skip=0; n_fail=0
# DNG export already uses every core per clip; MLV and preview run several clips at once
PAR=1
if [ $DNG = 0 ]; then PAR=$(nproc); [ "$PAR" -gt 6 ] && PAR=6; fi
[ -n "$M50_JOBS" ] && PAR="$M50_JOBS"
LOGS="$(mktemp -d)"
trap 'rm -rf "$LOGS"' EXIT
one() {   # kind src out name -> exit code; messages in $LOGS/name
    case $1 in
        preview) "$HERE/mlvcrx" "$2" --preview "$3.part.mp4" "${EXTRA[@]}" && mv "$3.part.mp4" "$3" ;;
        dng)     "$HERE/mlvcrx" "$2" --dng "$3.part" "${EXTRA[@]}" && mv "$3.part" "$3" ;;
        mlv)     "$HERE/mlvcrx" "$2" "$3.part" "${EXTRA[@]}" && mv "$3.part" "$3" ;;
    esac
}
finish() {   # name kind out rc
    echo "== $1"; tr '\r' '\n' < "$LOGS/$1" | grep -v '^[0-9]* frames$' | grep -v '^$' || true
    if [ "$4" = 0 ]; then echo "$2 $1" >> "$DONE"; n_done=$((n_done + 1))
    else echo "   FAILED, see above"; rm -rf "$3.part" "$3.part.mp4"; n_fail=$((n_fail + 1)); fi
}
declare -a q_pid q_name q_kind q_out
drain() {   # wait for the oldest running clip (keeps the printed order = clip order)
    local rc=0; wait "${q_pid[0]}" || rc=$?
    finish "${q_name[0]}" "${q_kind[0]}" "${q_out[0]}" $rc
    q_pid=("${q_pid[@]:1}"); q_name=("${q_name[@]:1}"); q_kind=("${q_kind[@]:1}"); q_out=("${q_out[@]:1}")
}
for ((i=${#pick[@]}-1; i>=0; i--)); do        # oldest first
    f="${pick[$i]}"
    name="$(basename "$f")"; clip="${name%.*}"
    if [ $PREVIEW = 1 ]; then kind=preview; out="$OUT/$clip.mp4"
    elif [ $DNG = 1 ]; then kind=dng; out="$OUT/$clip"
    else kind=mlv; out="$OUT/$name"; fi
    if [ -e "$out" ] || { [ $AGAIN = 0 ] && grep -qx "$kind $name" "$DONE"; }; then
        n_skip=$((n_skip + 1)); continue
    fi
    [ ${#q_pid[@]} -ge $PAR ] && drain
    one $kind "$f" "$out" > "$LOGS/$name" 2>&1 &
    q_pid+=($!); q_name+=("$name"); q_kind+=($kind); q_out+=("$out")
done
while [ ${#q_pid[@]} -gt 0 ]; do drain; done
echo "converted $n_done, already done $n_skip$([ $n_fail -gt 0 ] && echo ", FAILED $n_fail")$([ $ALL = 0 ] && [ ${#pick[@]} -lt ${#sorted[@]} ] && echo "; older sessions: add --all")"
