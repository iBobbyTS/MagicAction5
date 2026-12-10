#!/bin/sh
# Experiment-only: read boot facts once per boot, then exit. No camera API calls.
umask 077
PRIVATE=/data/magicaction5/boot-evidence
MEDIA=/mnt/media_rw/emulated/DCIM
BOOT_ID=$(cat /proc/sys/kernel/random/boot_id 2>/dev/null) || exit 0
case "$BOOT_ID" in
    ''|*[!0-9a-f-]*) exit 0 ;;
esac
[ ${#BOOT_ID} -eq 36 ] || exit 0
[ ! -L "$PRIVATE" ] || exit 0
mkdir -p "$PRIVATE" || exit 0
chmod 700 "$PRIVATE" || exit 0
RECORD="$PRIVATE/boot-$BOOT_ID.txt"
[ ! -L "$RECORD" ] || exit 0
if [ ! -e "$RECORD" ]; then
    {
        printf 'experiment=stock-abl-retention\n'
        printf 'boot_id=%s\n' "$BOOT_ID"
        printf '\n---date---\n'
        date
        printf '\n---uptime---\n'
        cat /proc/uptime
        printf '\n---cmdline---\n'
        cat /proc/cmdline
        printf '\n---identity---\n'
        id
        printf '\n---selinux---\n'
        if command -v getenforce >/dev/null 2>&1; then getenforce; else printf 'unavailable\n'; fi
        printf '\n---standby-debug-property---\n'
        if command -v getprop >/dev/null 2>&1; then getprop persist.dji.gst_frwk.debug; else printf 'unavailable\n'; fi
        printf '\n---mounts---\n'
        cat /proc/mounts
        printf '\nevidence_complete=1\n'
    } > "$RECORD" 2>&1 || exit 0
fi
# Only export if the real internal-media filesystem is mounted. No waiting loop.
if [ -d "$MEDIA" ] && awk '$2 == "/mnt/media_rw/emulated" { found=1 } END { exit !found }' /proc/mounts; then
    EXPORT="$MEDIA/MAGICACTION5_BOOT_$BOOT_ID.txt"
    if [ ! -e "$EXPORT" ] && [ ! -L "$EXPORT" ]; then
        cp "$RECORD" "$EXPORT" || :
    fi
fi
exit 0
