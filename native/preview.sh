#!/bin/sh
# The supervisor owns the shared touch fd until the original UI has resumed.
set -eu
duration="${1:-60}"
case "$duration" in *[!0-9]*|'') exit 2 ;; esac
if [ "$duration" -lt 5 ] || [ "$duration" -gt 1800 ]; then exit 2; fi
directory=/tmp/panel-client
original_seconds=90
mkdir -p "$directory"
if [ -f "$directory/preview.pid" ] && kill -0 "$(cat "$directory/preview.pid")" 2>/dev/null; then
    echo "A preview is already running"
    exit 1
fi

uptime_seconds() {
    read -r elapsed idle </proc/uptime
    echo "${elapsed%%.*}"
}
end_time="$(($(uptime_seconds) + duration))"

client_pid=
watchdog_pid=
ui_pid=
ui_suspended=
touch_open=
pause_pid=

restore_original() {
    if [ -n "$ui_suspended" ]; then
        dd if="$directory/before.raw" of=/dev/fb0 bs=4096 2>/dev/null || true
        kill -CONT "$ui_pid" 2>/dev/null || true
        ui_suspended=
    fi
    if [ -n "$touch_open" ]; then
        exec 3<&-
        touch_open=
    fi
}

cleanup() {
    trap - EXIT INT TERM HUP
    if [ -n "$pause_pid" ]; then kill "$pause_pid" 2>/dev/null || true; fi
    if [ -n "$client_pid" ]; then
        kill -TERM "$client_pid" 2>/dev/null || true
        wait "$client_pid" 2>/dev/null || true
    fi
    if [ -n "$watchdog_pid" ]; then kill "$watchdog_pid" 2>/dev/null || true; fi
    restore_original
    rm -f "$directory/preview.pid" "$directory/touch-grabbed" "$directory/touch-start"
}
trap cleanup EXIT INT TERM HUP
echo $$ > "$directory/preview.pid"

while :; do
    remaining="$((end_time - $(uptime_seconds)))"
    if [ "$remaining" -lt 5 ]; then break; fi
    ui_pid="$(pidof YZ61_UPDATE)"
    case "$ui_pid" in *' '*|'') echo "Expected one running YZ61 Qt process"; exit 1 ;; esac

    rm -f "$directory/touch-grabbed" "$directory/touch-start"
    exec 3</dev/input/event0
    touch_open=1
    PANEL_PREVIEW_TOUCH_FD=3 "$directory/panel-client" --seconds "$remaining" &
    client_pid=$!
    for attempt in 1 2 3 4; do
        if [ -f "$directory/touch-grabbed" ]; then break; fi
        kill -0 "$client_pid" 2>/dev/null || exit 1
        sleep 1
    done
    if [ ! -f "$directory/touch-grabbed" ]; then echo "Touch unavailable"; exit 1; fi

    dd if=/dev/fb0 of="$directory/before.raw" bs=4096 count=450 2>/dev/null
    # Arm the fallback before suspending the original UI.
    (
        exec 3<&-
        sleep "$((remaining + 10))"
        kill -TERM "$client_pid" 2>/dev/null || true
        dd if="$directory/before.raw" of=/dev/fb0 bs=4096 2>/dev/null || true
        kill -CONT "$ui_pid" 2>/dev/null || true
    ) &
    watchdog_pid=$!
    kill -STOP "$ui_pid"
    ui_suspended=1
    touch "$directory/touch-start"
    result=0
    wait "$client_pid" || result=$?
    client_pid=
    kill "$watchdog_pid" 2>/dev/null || true
    watchdog_pid=
    restore_original

    if [ "$result" -ne 42 ]; then exit "$result"; fi
    remaining="$((end_time - $(uptime_seconds)))"
    if [ "$remaining" -lt "$((original_seconds + 5))" ]; then break; fi
    echo "Original UI active for ${original_seconds}s"
    sleep "$original_seconds" &
    pause_pid=$!
    wait "$pause_pid"
    pause_pid=
done
