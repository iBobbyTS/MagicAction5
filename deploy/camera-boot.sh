#!/bin/sh
# AC204: systemd queues both camera units before /etc is mounted. Refresh the
# definitions once, without stop/start, from the writable data-init overlay.
set -eu
init=/etc/initscripts/data-init
backup=$init.ma5-original
stock=92f9255d66be8a3b47fe04c245147523ecf81ef541d5dcc6737f5b2dab6fbb90
installed=0f2674b3b99e3051fad3b3ad734d784eb7e2d81dd30b2cbb61d0cedc4b4a66b0
test "$(getprop ro.product.name)" = qcs8550_ac204
test -f "$init" && test ! -L "$init" || exit 1
test ! -L "$backup"
digest() { result=$(sha256sum "$1"); printf "%s\n" "${result%% *}"; }
current=$(digest "$init")
case "$current" in
    "$stock") ;;
    "$installed") test -f "$backup" ;;
    *) echo "Unknown data-init; refusing to replace it" >&2; exit 1 ;;
esac
if [ -e "$backup" ]; then
    test -f "$backup"
    test "$(digest "$backup")" = "$stock"
fi

case "${1:-}" in
    check) exit 0 ;;
    rollback)
        if [ "$current" = "$installed" ]; then mv "$backup" "$init"; fi
        exit 0 ;;
    install)
        test -f /etc/systemd/system/qmmf-server.service.d/95-magic-action5-video-log.conf
        if [ "$current" = "$installed" ]; then exit 0; fi ;;
    *) exit 2 ;;
esac

tmp=$(mktemp "$init.ma5.XXXXXX")
trap 'rm -f "$tmp"' EXIT
cp -p "$init" "$tmp"
if [ ! -e "$backup" ]; then
    test "$(digest "$tmp")" = "$stock"
    mv "$tmp" "$backup"
    tmp=$(mktemp "$init.ma5.XXXXXX")
    cp -p "$backup" "$tmp"
fi
cat >> "$tmp" <<'HOOK'

# MagicAction5: refresh camera units after the writable configuration is mounted.
ma5_status=$?
if [ -f /etc/systemd/system/qmmf-server.service.d/95-magic-action5-video-log.conf ] &&
   [ ! -e /run/magicaction5-camera-reload ]; then
    read -r ma5_start _ < /proc/uptime
    /usr/bin/timeout 3 /bin/systemctl daemon-reload
    ma5_result=$?
    read -r ma5_end _ < /proc/uptime
    printf "%s %s %s\n" "$ma5_start" "$ma5_end" "$ma5_result" > /run/magicaction5-camera-reload
fi
exit "$ma5_status"
HOOK
sh -n "$tmp"
test "$(digest "$tmp")" = "$installed"
mv "$tmp" "$init"
