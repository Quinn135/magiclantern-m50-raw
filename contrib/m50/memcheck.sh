#!/bin/bash
# Will this ML build boot on the M50 (fw 1.1.0)? Checks the memory ML takes from Canon.
#
#   contrib/m50/memcheck.sh [path/to/magiclantern ELF]   (default: platform/M50.110/build/magiclantern)
#
# Canon's cstart (ROM 0xe0040130) gives DryOS user_mem = 0x114920 bytes at 0xdc870 (RESTARTSTART).
# ML takes [RESTARTSTART, _bss_end) out of it; boot-d678.c then spins forever (black screen,
# green LED: what 3 MMU pages did on 2026-11-29) if less than MINIMUM_USER_MEM_LEFT = 0x80010
# is left. Exit 0 = fits with at least 16k to spare, 1 = would hang or too tight.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ELF="${1:-$HERE/../../platform/M50.110/build/magiclantern}"
NM="${ARM_NM:-$HOME/.platformio/packages/toolchain-gccarmnoneeabi/bin/arm-none-eabi-nm}"
USER_MEM_START=$((0xdc870)); USER_MEM_LEN=$((0x114920)); MIN_LEFT=$((0x80010)); MARGIN=$((0x4000))
end=$("$NM" "$ELF" | awk '$3=="_bss_end"{print $1}')
[ -n "$end" ] || { echo "no _bss_end in $ELF"; exit 1; }
end=$((16#$end))
taken=$((end - USER_MEM_START)); left=$((USER_MEM_LEN - taken)); spare=$((left - MIN_LEFT))
printf 'ML takes 0x%x of Canon user_mem 0x%x; 0x%x left, minimum 0x%x: %d bytes (%d KB) to spare\n' \
       $taken $USER_MEM_LEN $left $MIN_LEFT $spare $((spare / 1024))
if [ $spare -lt 0 ]; then echo "WOULD HANG AT BOOT: do not put this on the camera"; exit 1; fi
if [ $spare -lt $MARGIN ]; then echo "too tight (< 16 KB spare): not safe to try"; exit 1; fi
# a module that needs a symbol the core doesn't export fails to load (RAW video would vanish)
SYM="$(dirname "$ELF")/M50_110.sym"
MO="$HERE/../../modules/raw_video/mlv_lite/build/mlv_lite.mo"
if [ -f "$SYM" ] && [ -f "$MO" ]; then
    missing=$("${NM%nm}nm" -u "$MO" | awk '{print $2}' | while read -r s; do grep -qE " $s\$" "$SYM" || echo "$s"; done)
    if [ -n "$missing" ]; then echo "mlv_lite.mo needs symbols the core lacks: $missing"; exit 1; fi
    echo "mlv_lite.mo: all symbols resolve"
fi
echo "ok"
