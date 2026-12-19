#!/bin/bash
# Add Magic Lantern boot flags (EOS_DEVELOP + BOOTDISK) to an existing card,
# keeping its files. Clears the Canon Basic SCRIPT flag. Does not format.
# Best used on a card formatted in the camera.
# Usage: sudo ./make_ml_bootable.sh <partition UUID>
set -euo pipefail

PROTECTED="B2DA-30DA"
UUID="${1:?usage: $0 <partition UUID>}"
HERE="$(cd "$(dirname "$0")/../.." && pwd)"

for p in $PROTECTED; do
    [ "$UUID" = "$p" ] && { echo "Refusing: $UUID is a protected card"; exit 1; }
done

PART="$(readlink -f "/dev/disk/by-uuid/$UUID")"
[ -b "$PART" ] || { echo "No partition with UUID $UUID"; exit 1; }
DISK="/dev/$(lsblk -no PKNAME "$PART")"
[ "$(lsblk -dno RM "$DISK" | tr -d ' ')" = "1" ] || { echo "Refusing: $DISK is not removable"; exit 1; }
[ "$(lsblk -bdno SIZE "$DISK")" -le $((33 * 1024 * 1024 * 1024)) ] || { echo "Refusing: $DISK is larger than 32 GB"; exit 1; }

MNT="$(lsblk -no MOUNTPOINT "$PART" | head -1)"
[ -n "$MNT" ] && [ -f "$MNT/autoexec.bin" ] || { echo "Refusing: autoexec.bin not on card (camera would hang)"; exit 1; }

echo "Target: $PART ($UUID)"
lsblk -o NAME,SIZE,FSTYPE,LABEL,UUID "$DISK"
read -r -p "Add Magic Lantern boot flags to this card? Type YES: " ans
[ "$ans" = "YES" ] || { echo "Aborted"; exit 1; }

sync
umount "$MNT"
python3 "$HERE/tools/card-flags/edit_card_flags.py" --eos-develop --bootdisk --remove-unused-flags "$PART"
sync
echo "Boot sector strings now:"
dd if="$PART" bs=512 count=1 status=none | strings -n 6 | grep -E 'EOS_DEVELOP|BOOTDISK|SCRIPT'
echo "Done. Card can be removed."
