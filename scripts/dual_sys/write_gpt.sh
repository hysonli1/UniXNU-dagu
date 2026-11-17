#!/system/bin/sh
# Write the split GPT that partition.py planned, without resizing any filesystem.
#
# partition.py apply shrinks F2FS first and only then writes the table. On this board the
# kernel resize leaves a filesystem that Android refuses to mount, so the order is inverted:
# write the planned table here, then format userdata in recovery so a fresh filesystem is
# created at the new size. Nothing in this script touches a filesystem.
set -eu
cd "$(dirname "$0")"

stop() { echo "STOP: $*" >&2; exit 1; }
[ "$(id -u)" = 0 ] || stop "root recovery required"
[ -n "$(getprop ro.twrp.version)" ] || stop "TWRP required"
[ "$(getprop sys.boot_completed)" != 1 ] || stop "Android is running"
for command in sha256sum cmp dd blockdev sync umount; do
    command -v "$command" >/dev/null || stop "missing command: $command"
done
sha256sum -c SHA256SUMS || stop "bundle changed or upload incomplete"
. ./plan.env
[ "$(uname -r)" = "$KERNEL" ] || stop "kernel changed since planning"
serial=$(getprop ro.serialno)
[ -n "$serial" ] || serial=$(getprop ro.boot.serialno)
[ "$serial" = "$HARDWARE_SERIAL" ] || stop "wrong device"
[ "$(blockdev --getsize64 "$DISK")" = "$DISK_BYTES" ] || stop "disk size changed"
[ "$(blockdev --getss "$DISK")" = "$SECTOR" ] || stop "sector size changed"

read_primary() { dd if="$DISK" of="$1" bs="$SECTOR" count="$PRIMARY_BLOCKS" 2>/dev/null; }
read_backup() { dd if="$DISK" of="$1" bs="$SECTOR" skip="$BACKUP_LBA" count="$BACKUP_BLOCKS" 2>/dev/null; }

case "${1:-check}" in
check)
    read_primary cur-primary.read
    read_backup cur-backup.read
    if cmp -s cur-primary.read gpt-primary.after && cmp -s cur-backup.read gpt-backup.after; then
        echo "CHECK OK: the split is already in place; nothing to write"
        exit 0
    fi
    if cmp -s cur-primary.read gpt-primary.before && cmp -s cur-backup.read gpt-backup.before; then
        echo "CHECK OK: current table is the unsplit original; ready to write the split"
    else
        echo "CHECK OK: current table matches neither original nor split; inspect before writing"
    fi
    exit 0
    ;;
apply)
    [ "${2:-}" = "SPLIT $HARDWARE_SERIAL" ] || stop "explicit device confirmation required"
    if mount | grep -q " on /data "; then
        umount /data || stop "cannot unmount /data; GPT unchanged, do not force or use lazy unmount"
    fi
    read_primary cur-primary.read
    read_backup cur-backup.read
    if cmp -s cur-primary.read gpt-primary.after && cmp -s cur-backup.read gpt-backup.after; then
        echo "DONE: the split is already in place; nothing written"
        exit 0
    fi
    echo "Writing backup GPT"
    dd if=gpt-backup.after of="$DISK" bs="$SECTOR" seek="$BACKUP_LBA" conv=notrunc
    sync
    read_backup verify-backup.read
    cmp verify-backup.read gpt-backup.after || stop "backup GPT readback failed; inspect both copies"
    echo "Backup GPT verified; writing primary GPT"
    dd if=gpt-primary.after of="$DISK" bs="$SECTOR" conv=notrunc
    sync
    read_primary verify-primary.read
    read_backup verify-backup2.read
    cmp verify-primary.read gpt-primary.after || stop "primary GPT readback failed; inspect both copies"
    cmp verify-backup2.read gpt-backup.after || stop "backup GPT changed during the write; inspect both copies"
    echo "DONE: split written and read back"
    echo "userdata is now smaller than its filesystem. Format Data in recovery before booting"
    echo "Android, so a fresh filesystem is created at the new size."
    ;;
*) stop "usage: sh write_gpt.sh check | apply \"SPLIT SERIAL\"" ;;
esac
