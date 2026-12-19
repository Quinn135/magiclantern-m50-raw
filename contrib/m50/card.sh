#!/bin/bash
# Everyday M50 card chores, by filesystem UUID (never by /dev name).
#
#   ./card.sh update [UUID] [--zip Z]  copy the latest build (autoexec.bin, ML/modules) to the ML card;
#                                     refuses a build that would hang at boot (memcheck.sh).
#                                     --zip: an older build instead, e.g. the 1-page rollback in
#                                     ~/.cache/m50-ml/magiclantern-1page-2026-11-30.zip
#   ./card.sh import [UUID] [--mlv] [--dng] [--dual] [--all] [--again]
#                                     previews, plus MLVs for MLV App (--mlv) and/or CinemaDNG for
#                                     Resolve (--dng), of the LATEST SESSION only (--all: every clip)
#                                     --dual: also DNGs, and Dual ISO clips get merged to HDR DNGs
#   ./card.sh list   [UUID] [--all]   table of the latest session's clips (what each take was)
#   ./card.sh check  [UUID] [N]       newest N clips (3): one whole picture per frame? repeats,
#                                     dark edges, jitter (framecheck.py; Open Gate / Tall 5x tests)
#   ./card.sh tests  [UUID] [--no-frames]  the camera's one-pick tests T1..T7: newest clip of each,
#                                     PASS / FAIL / CHECK + a block to send to Claude (testcheck.py)
#   ./card.sh stack  [UUID] [CLIP] [--frames N]  night stack: a still scene's frames averaged into
#                                     one clean raw photo (newest clip, or CLIP = M30-2037);
#                                     -> m50-dng/stacks/CLIP_stackN.dng on thin (stack.py)
#   ./card.sh doctor [UUID]           before a shoot: is the build current, risky TEST settings on?
#   ./card.sh after  [UUID]           after a shoot: report --stops, list, import --dual, eject
#   ./card.sh eject  [UUID]           unmount and power off the card reader
#   ./card.sh report [UUID] [--boots N]  what happened in the last boots: takes and how each ended,
#                                     crashes, readouts/fps, sensor gain and high-fps test logs
#   (raw brightness of clips: contrib/m50/rawstats.py A.MLV B.MLV ... = stops between them)
#
# UUID defaults to $M50_CARD_UUID, else B2DA-30DA (the EOS_DIGITAL ML card).
# Imports go to the drive labelled "thin" (mounted if needed), folders m50-previews, m50-converted,
# m50-dng. M50_OUT=/some/folder overrides that.
# Nothing here formats a card or touches ML/SETTINGS or DCIM. `update` only overwrites
# autoexec.bin and ML/modules files from platform/M50.110/build/magiclantern.zip, and it
# refuses a card that has no autoexec.bin (a card ML was never set up on).
set -euo pipefail

CMD="${1:-}"; shift || true
UUID="${M50_CARD_UUID:-B2DA-30DA}"
# a card UUID looks like B2DA-30DA (FAT/exFAT); anything else is the command's own argument
if [ $# -gt 0 ] && [[ "$1" =~ ^[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}$ ]]; then UUID="$1"; shift; fi

HERE="$(cd "$(dirname "$0")" && pwd)"

# where imports go: $M50_OUT, else the drive labelled "thin" (mounted through udisks
# when it isn't yet). No silent fallback to the home drive.
out_dir() {
    if [ -n "${M50_OUT:-}" ]; then mkdir -p "$M50_OUT" && echo "$M50_OUT"; return; fi
    local dev=/dev/disk/by-label/thin mp
    [ -e "$dev" ] || { echo "the drive 'thin' is not connected (or set M50_OUT=/folder)" >&2; exit 1; }
    mp="$(findmnt -rn -o TARGET -S "$(readlink -f "$dev")" | head -1)"
    if [ -z "$mp" ]; then
        udisksctl mount -b "$dev" --no-user-interaction >&2 || { echo "could not mount 'thin'" >&2; exit 1; }
        mp="$(findmnt -rn -o TARGET -S "$(readlink -f "$dev")" | head -1)"
    fi
    [ -n "$mp" ] && [ -w "$mp" ] || { echo "'thin' is not writable at ${mp:-?}" >&2; exit 1; }
    echo "$mp"
}
TOP="$(cd "$HERE/../.." && pwd)"
ZIP="$TOP/platform/M50.110/build/magiclantern.zip"
DEV="/dev/disk/by-uuid/$UUID"

die() { echo "error: $*" >&2; exit 1; }

mountpoint_of() {
    [ -e "$DEV" ] || die "no card with UUID $UUID is plugged in (lsblk -o NAME,LABEL,UUID to check)"
    local part; part="$(readlink -f "$DEV")"
    local mp; mp="$(findmnt -no TARGET "$part" 2>/dev/null | head -1 || true)"
    if [ -z "$mp" ]; then
        udisksctl mount -b "$part" >/dev/null
        mp="$(findmnt -no TARGET "$part" | head -1)"
    fi
    [ -n "$mp" ] || die "could not mount $part"
    echo "$mp"
}

case "$CMD" in
update)
    if [ "${1:-}" = --zip ]; then
        ZIP="${2:?--zip needs a file}"; [ -f "$ZIP" ] || die "no $ZIP"
        echo "using $ZIP (memory check skipped: use only builds that booted before)"
    else
        [ -f "$ZIP" ] || die "no build: run make -C platform/M50.110 first"
        "$HERE/memcheck.sh" || die "this build would not boot safely: not copying it"
    fi
    MP="$(mountpoint_of)"
    [ -f "$MP/autoexec.bin" ] || die "$MP has no autoexec.bin: not an ML card, not touching it"
    if findmnt -no OPTIONS "$MP" | grep -q '^ro\b\|,ro,\|^ro,'; then
        die "card is read-only: slide the lock switch on the card (or its adapter) up to unlock, plug it in again"
    fi
    TMP="$(mktemp -d)"; trap 'rm -rf "$TMP"' EXIT
    unzip -q "$ZIP" -d "$TMP"
    echo "card $UUID at $MP, build $(unzip -l "$ZIP" autoexec.bin | awk '$4=="autoexec.bin"{print $2, $3}')"
    cp "$TMP/autoexec.bin" "$MP/autoexec.bin"
    mkdir -p "$MP/ML/modules"
    cp "$TMP"/ML/modules/* "$MP/ML/modules/"
    # a stale .hid from an older build hides a module that this build ships
    for mo in "$TMP"/ML/modules/*.mo; do
        n="$(basename "$mo" .mo)"
        [ -e "$TMP/ML/modules/$n.hid" ] || rm -f "$MP/ML/modules/$n.hid"
    done
    sync
    bad=0
    for f in autoexec.bin $(cd "$TMP" && ls ML/modules/*); do
        cmp -s "$TMP/$f" "$MP/$f" || { echo "MISMATCH $f"; bad=1; }
    done
    [ $bad = 0 ] && echo "copied and verified: autoexec.bin + $(ls "$TMP"/ML/modules | wc -l) module files" || die "verify failed"
    # modules on the card that this build does not ship (e.g. rawdump) keep their old copy
    for mo in "$MP"/ML/modules/*.mo; do
        n="$(basename "$mo")"
        [ -e "$TMP/ML/modules/$n" ] && continue
        src="$(ls "$TOP"/modules/*/build/"$n" "$TOP"/modules/*/*/build/"$n" 2>/dev/null | head -1 || true)"
        if [ -n "$src" ] && cmp -s "$src" "$mo"; then
            echo "note: $n is not in the zip; the card's copy matches modules/.../build/$n"
        elif [ -n "$src" ] && [ "$src" -nt "$mo" ]; then
            cp "$src" "$mo" && sync && cmp -s "$src" "$mo" && echo "updated $n from modules/.../build (not in the zip)"
        else
            echo "note: $n is not in the zip and may be from an older build (rebuild it, or turn it off in the ML Modules tab)"
        fi
    done
    ;;
import)
    OUT="$(out_dir)"
    MP="$(mountpoint_of)"
    SRC="$MP/DCIM/100CANON"
    [ -d "$SRC" ] || die "no $SRC"
    make -s -C "$HERE/mlvcrx" >/dev/null
    PASS=()
    for opt in "$@"; do case "$opt" in --all|--again) PASS+=("$opt") ;; esac; done
    echo "previews -> $OUT/m50-previews"
    "$HERE/mlvcrx/convert_all.sh" "$SRC" "$OUT/m50-previews" --preview "${PASS[@]}" | grep -v "^ *$"
    for opt in "$@"; do
        case "$opt" in
        --mlv) echo "MLVs for MLV App -> $OUT/m50-converted"
               "$HERE/mlvcrx/convert_all.sh" "$SRC" "$OUT/m50-converted" "${PASS[@]}" ;;
        --dng|--dual)
               [ "$opt" = --dual ] && [[ " $* " == *" --dng "* ]] && continue   # done once
               echo "DNG folders for Resolve -> $OUT/m50-dng"
               "$HERE/mlvcrx/convert_all.sh" "$SRC" "$OUT/m50-dng" --dng "${PASS[@]}" ;;
        esac
    done
    if [[ " $* " == *" --dual "* ]]; then
        echo "Dual ISO: merging clips that have the interlaced pattern (others are left as they are)"
        for d in "$OUT/m50-dng"/*/; do
            [ -d "$d" ] && [ ! -e "$d/.dualiso" ] || continue
            first="$(ls "$d" | grep -i '\.dng$' | head -1 || true)"
            [ -n "$first" ] || continue
            if python3 "$HERE/dualiso.py" --check "$d/$first" >/dev/null 2>&1; then
                echo "  $(basename "$d"): Dual ISO"
                python3 "$HERE/dualiso.py" "$d" --inplace | tail -2 | sed 's/^/    /'
                touch "$d/.dualiso"
                mkdir -p "$OUT/m50-previews"
                python3 "$HERE/dualiso.py" --preview "$d" "$OUT/m50-previews/$(basename "$d")-dualiso.mp4" | sed 's/^/    /' || true
            fi
        done
    fi
    df -h "$OUT" | awk 'NR==2{print "thin: " $4 " free"}'
    ;;
check)
    # is every frame one whole picture? (Open Gate 3x3 / Tall 5x): newest N clips, default 3
    MP="$(mountpoint_of)"
    SRC="$MP/DCIM/100CANON"
    make -s -C "$HERE/mlvcrx" >/dev/null
    N="${1:-3}"
    for c in $(ls -t "$SRC"/*.MLV 2>/dev/null | head -n "$N"); do
        python3 -I "$HERE/framecheck.py" "$c" --frames 4
    done
    ;;
tests)
    # the one-pick tests T1..T7 (read only)
    MP="$(mountpoint_of)"
    make -s -C "$HERE/mlvcrx" >/dev/null
    python3 -I "$HERE/testcheck.py" "$MP" "$@"
    ;;
stack)
    # many frames of a still scene -> one clean raw photo (stack.py), newest clip by default
    MP="$(mountpoint_of)"
    SRC="$MP/DCIM/100CANON"
    make -s -C "$HERE/mlvcrx" >/dev/null
    OUT="$(out_dir)"
    CLIP=""; PASS=()
    while [ $# -gt 0 ]; do
        case "$1" in
            --frames) PASS+=(--frames "$2"); shift 2 ;;
            --*) PASS+=("$1"); shift ;;
            *) CLIP="$1"; shift ;;
        esac
    done
    if [ -n "$CLIP" ]; then
        c="$SRC/${CLIP%.MLV}.MLV"
    else
        c="$(ls -t "$SRC"/*.MLV 2>/dev/null | head -n 1)"
    fi
    [ -f "$c" ] || die "no clip ${CLIP:-on the card}"
    mkdir -p "$OUT/m50-dng/stacks"
    n=48; for ((i=0; i<${#PASS[@]}; i++)); do [ "${PASS[$i]}" = --frames ] && n="${PASS[$((i+1))]}"; done
    python3 -I "$HERE/stack.py" "$c" "$OUT/m50-dng/stacks/$(basename "${c%.MLV}")_stack$n.dng" "${PASS[@]}"
    ;;
list)
    MP="$(mountpoint_of)"
    SRC="$MP/DCIM/100CANON"
    make -s -C "$HERE/mlvcrx" >/dev/null
    ALL=0; for opt in "$@"; do [ "$opt" = --all ] && ALL=1; done
    shopt -s nullglob nocaseglob
    mapfile -t sorted < <(for f in "$SRC"/*.mlv; do echo "$(stat -L -c %Y "$f") $f"; done | sort -rn)
    pick=(); prev=""
    for line in "${sorted[@]}"; do
        t="${line%% *}"; f="${line#* }"
        if [ $ALL = 0 ] && [ -n "$prev" ] && [ $((prev - t)) -gt 5400 ]; then break; fi
        pick+=("$f"); prev="$t"
    done
    printf "%-13s %-5s %-10s %-7s %-6s %-6s %-8s %-9s %s\n" clip time size readout bits ISO frames length notes
    for ((i=${#pick[@]}-1; i>=0; i--)); do
        f="${pick[$i]}"
        info="$("$HERE/mlvcrx/mlvcrx" "$f" --info 2>/dev/null || true)"
        [ -n "$info" ] || { printf "%-13s (empty or unreadable)\n" "$(basename "$f")"; continue; }
        size="$(echo "$info" | awk '/^ *size/{print $2}' | tr -d ,)"
        bits="$(echo "$info" | awk '/^ *format/{print $2}')"
        ll="$(echo "$info" | grep -q "lossless" && echo " LL" || echo "")"
        ro="$(echo "$info" | awk '/^ *readout/{print $2}')"
        case "$ro" in 1x1) ro="1:1" ;; "") ro="?" ;; esac
        fr="$(echo "$info" | awk '/^ *frames/{print $2; exit}')"
        iso="$(echo "$info" | awk '/^ *exposure/{ if ($3 ~ /^[0-9]+,?$/) { gsub(",", "", $3); print $3 } else print "auto" }')"
        len="$(echo "$info" | grep -m1 -oE '[0-9.]+ s\)' | tr -d ' )')"
        notes=""
        echo "$info" | grep -q "timelapse" && notes="timelapse $(echo "$info" | awk '/timelapse/{print $5"s"}')"
        echo "$info" | grep -q "squeezed" && notes="$notes stretch 1.67x"
        pre="$(echo "$info" | sed -n 's/^ *clip *preset \([^;]*\);.*/\1/p')"
        [ -n "$pre" ] && notes="$pre $notes"
        printf "%-13s %-5s %-10s %-7s %-6s %-6s %-8s %-9s %s\n" "$(basename "$f")" "$(date -d @"$(stat -L -c %Y "$f")" +%H:%M)" \
            "$size" "$ro" "$bits$ll" "${iso:-?}" "$fr" "$len" "$notes"
    done
    [ $ALL = 0 ] && [ ${#pick[@]} -lt ${#sorted[@]} ] && echo "(latest session only: --all for every clip)"
    ;;
doctor)
    MP="$(mountpoint_of)"
    python3 "$HERE/doctor.py" "$MP" || true
    ;;
report)
    MP="$(mountpoint_of)"
    python3 "$HERE/report.py" "$MP" "$@"
    ;;
after)
    "$0" report "$UUID" --stops
    echo; "$0" list "$UUID"
    echo; "$0" import "$UUID" --dual
    echo; "$0" eject "$UUID"
    ;;
eject)
    [ -e "$DEV" ] || { echo "card $UUID is not plugged in"; exit 0; }
    part="$(readlink -f "$DEV")"
    disk="/dev/$(lsblk -no PKNAME "$part")"
    sync
    # a file manager window keeps the card busy; the force unmount detaches it anyway
    udisksctl unmount -b "$part" >/dev/null 2>&1 || udisksctl unmount --force -b "$part" >/dev/null 2>&1 || true
    if findmnt -no TARGET "$part" >/dev/null 2>&1; then die "still mounted, close any window showing the card"; fi
    if udisksctl power-off -b "$disk" >/dev/null 2>&1; then
        echo "card unmounted and powered off: safe to remove"
    else
        echo "card unmounted (all data written): safe to remove. The reader could not be powered off;"
        echo "unplug and replug the reader before using it again."
    fi
    ;;
*)
    sed -n '2,24p' "$0" | grep '^#'; exit 1 ;;
esac
