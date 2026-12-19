#!/bin/bash
# Prepare a Canon Basic script card that enables the M50 boot flag.
# Usage: sudo ./make_script_card.sh <FAT-partition-UUID>
# Refuses to run on anything that isn't a small removable FAT partition,
# and on any UUID listed in PROTECTED.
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
RM="$(lsblk -dno RM "$DISK" | tr -d ' ')"
SIZE="$(lsblk -bdno SIZE "$DISK")"
[ "$RM" = "1" ] || { echo "Refusing: $DISK is not removable"; exit 1; }
[ "$SIZE" -le $((33 * 1024 * 1024 * 1024)) ] || { echo "Refusing: $DISK is larger than 32 GB (SDHC max)"; exit 1; }

echo "Target: $PART on $DISK ($((SIZE / 1000000000)) GB), UUID $UUID"
lsblk -o NAME,SIZE,FSTYPE,LABEL,UUID "$DISK"
read -r -p "Erase this card and make it a script card? Type YES: " ans
[ "$ans" = "YES" ] || { echo "Aborted"; exit 1; }

for m in $(lsblk -nro MOUNTPOINT "$DISK" | grep -v '^$' || true); do umount "$m"; done

mkfs.vfat -F 32 -n M50SCRIPT "$PART"
python3 "$HERE/tools/card-flags/edit_card_flags.py" --script "$PART"

MNT="$(mktemp -d)"
mount "$PART" "$MNT"
printf 'for DC_scriptdisk' > "$MNT/script.req"
cat > "$MNT/extend.m" <<'EOF'
private sub Initialize()
EnableBootDisk()
end sub
EOF
sync
ls -la "$MNT"
umount "$MNT"
rmdir "$MNT"
sync
echo "Done. New UUID: $(lsblk -no UUID "$PART")"
