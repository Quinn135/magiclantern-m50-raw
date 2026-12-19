#!/bin/bash
# Add Magic Lantern boot flags (EOS_DEVELOP + BOOTDISK) to an exFAT card
# (e.g. one formatted in the camera), keeping all its files. Does not format.
# Saves the original boot region first so the change can be undone:
#   sudo dd if=<backup> of=<partition> bs=512 count=24 conv=notrunc
# Usage: sudo ./make_ml_bootable_exfat.sh <partition UUID> <backup dir>
set -euo pipefail

UUID="${1:?usage: $0 <partition UUID> <backup dir>}"
BACKUP_DIR="${2:?usage: $0 <partition UUID> <backup dir>}"
HERE="$(cd "$(dirname "$0")/../.." && pwd)"

PART="$(readlink -f "/dev/disk/by-uuid/$UUID")"
[ -b "$PART" ] || { echo "No partition with UUID $UUID"; exit 1; }
DISK="/dev/$(lsblk -no PKNAME "$PART")"
[ "$(lsblk -dno RM "$DISK" | tr -d ' ')" = "1" ] || { echo "Refusing: $DISK is not removable"; exit 1; }
[ "$(lsblk -no FSTYPE "$PART")" = "exfat" ] || { echo "Refusing: $PART is not exFAT"; exit 1; }

MNT="$(lsblk -no MOUNTPOINT "$PART" | head -1)"
[ -n "$MNT" ] && [ -f "$MNT/autoexec.bin" ] || { echo "Refusing: autoexec.bin not on card (camera would hang)"; exit 1; }

echo "Target: $PART ($UUID)"
lsblk -o NAME,SIZE,FSTYPE,LABEL,UUID "$DISK"
echo "Files are kept. Only the boot record flags change."
read -r -p "Add Magic Lantern boot flags to this card? Type YES: " ans
[ "$ans" = "YES" ] || { echo "Aborted"; exit 1; }

sync
umount "$MNT"

mkdir -p "$BACKUP_DIR"
BK="$BACKUP_DIR/bootrecord-$UUID-$(date +%Y%m%d-%H%M%S).bin"
dd if="$PART" of="$BK" bs=512 count=24 status=none
chown --reference="$BACKUP_DIR" "$BK"
echo "Saved original boot region to $BK"

python3 "$HERE/tools/card-flags/edit_card_flags.py" --eos-develop --bootdisk "$PART"
sync

echo "Flags now in boot record:"
dd if="$PART" bs=512 count=1 status=none | strings -n 8 | grep -E 'EOS_DEVELOP|BOOTDISK' || true
echo "Filesystem check (read-only):"
fsck.exfat -n "$PART" || echo "fsck reported a problem - restore with the dd command at the top of this script"
echo "Done. Card can be removed."
