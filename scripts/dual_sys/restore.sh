#!/system/bin/sh
# Restore the GPT saved by partition.py before the split.
#
# Run only from a bundle built by restore_gpt.py, which carries gpt-primary.before,
# gpt-backup.before, plan.env and SHA256SUMS. Nothing here touches a filesystem: the F2FS
# resize is not undone, so a restored table leaves userdata larger than its filesystem,
# which Android boots on; grow it afterwards if the full capacity is wanted.
set -eu
cd "$(dirname "$0")"

stop() { echo "STOP: $*" >&2; exit 1; }
[ "$(id -u)" = 0 ] || stop "root recovery required"
[ -n "$(getprop ro.twrp.version)" ] || stop "TWRP required"
[ "$(getprop sys.boot_completed)" != 1 ] || stop "Android is running"
for command in sha256sum cmp dd blockdev readlink sync umount; do
    command -v "$command" >/dev/null || stop "missing command: $command"
done
sha256sum -c SHA256SUMS || stop "bundle changed or upload incomplete"
. ./plan.env
[ "$(uname -r)" = "$KERNEL" ] || stop "kernel changed since the bundle was made"
serial=$(getprop ro.serialno)
[ -n "$serial" ] || serial=$(getprop ro.boot.serialno)
[ "$serial" = "$HARDWARE_SERIAL" ] || stop "wrong device"
[ "$(blockdev --getsize64 "$DISK")" = "$DISK_BYTES" ] || stop "disk size changed"
[ "$(blockdev --getss "$DISK")" = "$SECTOR" ] || stop "sector size changed"

read_gpt() {
    dd if="$DISK" of="$1" bs="$SECTOR" count="$PRIMARY_BLOCKS" 2>/dev/null
}
read_backup() {
    dd if="$DISK" of="$1" bs="$SECTOR" skip="$BACKUP_LBA" count="$BACKUP_BLOCKS" 2>/dev/null
}

case "${1:-check}" in
check)
    read_gpt current-primary.read
    read_backup current-backup.read
    if cmp -s current-primary.read gpt-primary.before && cmp -s current-backup.read gpt-backup.before; then
        echo "CHECK OK: the original GPT is already in place; nothing to restore"
    else
        echo "CHECK OK: current GPT differs from the bundle, restore is possible"
        if cmp -s current-primary.read gpt-primary.after && cmp -s current-backup.read gpt-backup.after; then
            echo "  current state matches the split that was applied"
        else
            echo "  current state matches neither the bundle before nor after: inspect before restoring"
        fi
    fi
    exit 0
    ;;
apply)
    [ "${2:-}" = "RESTORE $HARDWARE_SERIAL" ] || stop "explicit device confirmation required"
    # /data must be unmounted: the kernel must not keep a stale partition view while the
    # table changes underneath it.
    if mount | grep -q " on /data "; then
        umount /data || stop "cannot unmount /data; GPT unchanged, do not force or use lazy unmount"
    fi
    read_gpt current-primary.read
    read_backup current-backup.read
    if cmp -s current-primary.read gpt-primary.before && cmp -s current-backup.read gpt-backup.before; then
        echo "DONE: the original GPT is already in place; nothing written"
        exit 0
    fi
    # Backup region first, as the UEFI order asks, then the primary.
    echo "Writing backup GPT"
    dd if=gpt-backup.before of="$DISK" bs="$SECTOR" seek="$BACKUP_LBA" conv=notrunc
    sync
    read_backup verify-backup.read
    cmp verify-backup.read gpt-backup.before || stop "backup GPT readback failed; recovery is still running, inspect both copies"
    echo "Backup GPT verified; writing primary GPT"
    dd if=gpt-primary.before of="$DISK" bs="$SECTOR" conv=notrunc
    sync
    read_gpt verify-primary.read
    read_backup verify-backup2.read
    cmp verify-primary.read gpt-primary.before || stop "primary GPT readback failed; inspect both copies"
    cmp verify-backup2.read gpt-backup.before || stop "backup GPT changed during the write; inspect both copies"
    echo "DONE: original GPT restored and read back"
    echo "Reboot into recovery to refresh the partition view. userdata is larger than its"
    echo "filesystem now; Android boots on that, and the filesystem can be grown later."
    ;;
*) stop "usage: sh restore.sh check | apply \"RESTORE SERIAL\"" ;;
esac
