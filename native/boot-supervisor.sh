#!/bin/sh
# Supervise the native UI on the existing factory system. A deliberate exit,
# any crash, or loss of the supervisor returns this boot to the factory UI.
set -eu
BIN=${1:-/usr/data/panel-client/panel-client}
RUNTIME=/tmp/panel-client
mkdir -p "$RUNTIME"
chmod 700 "$RUNTIME"
# Do not compete with development previews or another supervisor.
if [ -f "$RUNTIME/preview.pid" ] && kill -0 "$(cat "$RUNTIME/preview.pid")" 2>/dev/null; then exit 1; fi
lock="$RUNTIME/managed.lock"
mkdir "$lock" || exit 1
ui_pid= child= guard= touch_open= suspended= pause=
cleanup() {
    trap - EXIT INT TERM HUP
    [ -z "$pause" ] || kill "$pause" 2>/dev/null || true
    if [ -n "$child" ]; then kill -TERM "$child" 2>/dev/null || true; wait "$child" 2>/dev/null || true; fi
    restore
    [ -z "$guard" ] || kill "$guard" 2>/dev/null || true
    rm -f "$RUNTIME/touch-grabbed" "$RUNTIME/touch-start" "$RUNTIME/preview.pid"
    rmdir "$lock" 2>/dev/null || true
}
restore() {
    if [ -n "$suspended" ]; then
        dd if="$RUNTIME/before.raw" of=/dev/fb0 bs=4096 2>/dev/null || true
        kill -CONT "$ui_pid" 2>/dev/null || true
        suspended=
    fi
    if [ -n "$touch_open" ]; then exec 3<&-; touch_open=; fi
}
trap cleanup EXIT INT TERM HUP
echo $$ > "$RUNTIME/preview.pid"
owner=$$
mode=--boot-menu
while :; do
    ui_pid=$(pidof YZ61_UPDATE || true)
    case "$ui_pid" in ''|*' '*) echo 'Factory UI unavailable or ambiguous'; exit 1 ;; esac
    rm -f "$RUNTIME/touch-grabbed" "$RUNTIME/touch-start"
    exec 3</dev/input/event0
    touch_open=1
    PANEL_PREVIEW_TOUCH_FD=3 "$BIN" "$mode" &
    child=$!
    mode=--managed
    for i in 1 2 3 4 5; do
        [ ! -f "$RUNTIME/touch-grabbed" ] || break
        kill -0 "$child" 2>/dev/null || exit 1
        sleep 1
    done
    [ -f "$RUNTIME/touch-grabbed" ] || exit 1
    dd if=/dev/fb0 of="$RUNTIME/before.raw" bs=4096 count=450 2>/dev/null
    # Independent guardian retains neither the touch fd nor the child shell's
    # trap. It restores Qt even if this supervisor is killed unexpectedly.
    (
        trap - EXIT INT TERM HUP
        exec 3<&-
        while kill -0 "$owner" 2>/dev/null; do sleep 2; done
        kill -TERM "$child" 2>/dev/null || true
        sleep 1
        kill -KILL "$child" 2>/dev/null || true
        dd if="$RUNTIME/before.raw" of=/dev/fb0 bs=4096 2>/dev/null || true
        kill -CONT "$ui_pid" 2>/dev/null || true
        rm -f "$RUNTIME/preview.pid" "$RUNTIME/touch-grabbed" "$RUNTIME/touch-start"
        rmdir "$lock" 2>/dev/null || true
    ) &
    guard=$!
    kill -STOP "$ui_pid"
    suspended=1
    touch "$RUNTIME/touch-start"
    rc=0
    wait "$child" || rc=$?
    child=
    restore
    kill "$guard" 2>/dev/null || true
    guard=
    if [ "$rc" -ne 42 ]; then exit "$rc"; fi
    echo 'Original UI active for 90s'
    sleep 90 &
    pause=$!
    wait "$pause"
    pause=
done
