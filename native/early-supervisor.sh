#!/bin/sh
# Choice-only UI runs early. S70 later reads its atomically published exit
# status: 43=new UI, everything else=stock. No Qt process during the chooser.
set -u
RUNTIME=/tmp/panel-client
PERSIST=/usr/data/panel-client
USERDATA=/usr/data
SD_SYS=/mnt/sdcard/sys
CMDLINE=/proc/cmdline
# Only normal system boots; do not interrupt factory update/recovery paths.
allowed() {
    [ -f "$PERSIST/enabled" ] && [ -x "$1" ] || return 1
    grep -Eq '(^| )root=ubi0:system( |$)' "$CMDLINE" || return 1
    [ ! -s "$USERDATA/OTA_ACTION" ] && [ ! -s "$USERDATA/UPDATE_RET" ] || return 1
    for p in "$USERDATA/sys/yz61_update" "$SD_SYS"; do
        if [ -f "$p" ]; then [ ! -s "$p" ] || return 1; fi
        if [ -d "$p" ] && [ -n "$(ls -A "$p" 2>/dev/null)" ]; then return 1; fi
    done
    return 0
}
read_pid() {
    [ -f "$1" ] || return 1
    p=$(cat "$1" 2>/dev/null) || return 1
    case "$p" in ''|*[!0-9]*|0|1) return 1 ;; esac
    printf '%s\n' "$p"
}
stop_pid() {
    p=$(read_pid "$1") || return 0
    if kill -0 "$p" 2>/dev/null; then
        kill -TERM "$p" 2>/dev/null || true
        sleep 1
        kill -KILL "$p" 2>/dev/null || true
    fi
}
stop_choice() {
    mkdir -p "$RUNTIME" || return 0
    touch "$RUNTIME/choice.cancel"
    # Child first: must release touch before factory UI starts. The supervisor
    # handles normal reaping; extra stop covers an unresponsive/dead parent.
    stop_pid "$RUNTIME/choice.child"
    stop_pid "$RUNTIME/choice.pid"
}
prepare() {
    mkdir -p "$RUNTIME" && chmod 700 "$RUNTIME"
}
publish() {
    r=0; [ "$1" -ne 43 ] || r=43
    [ ! -f "$RUNTIME/choice.cancel" ] || r=0
    printf '%s\n' "$r" >"$RUNTIME/choice.result.$$.new" && mv "$RUNTIME/choice.result.$$.new" "$RUNTIME/choice.result"
}
choose() {
    BIN=$1
    prepare || exit 1
    mkdir "$RUNTIME/choice.lock" || exit 1
    owner=$$; child=; guard=; rc=0
    echo "$owner" >"$RUNTIME/choice.pid"
    cleanup_choice() {
        trap - EXIT INT TERM HUP
        if [ -n "$child" ]; then
            kill -TERM "$child" 2>/dev/null || true
            sleep 1
            kill -KILL "$child" 2>/dev/null || true
            wait "$child" 2>/dev/null || true
        fi
        [ -z "$guard" ] || kill "$guard" 2>/dev/null || true
        rm -f "$RUNTIME/choice.pid" "$RUNTIME/choice.child"
        rmdir "$RUNTIME/choice.lock" 2>/dev/null || true
        publish "$rc"
    }
    trap cleanup_choice EXIT
    trap 'rc=0; exit 1' INT TERM HUP
    [ ! -f "$RUNTIME/choice.cancel" ] && allowed "$BIN" || exit 0
    unset PANEL_PREVIEW_TOUCH_FD
    "$BIN" --choose-only &
    child=$!
    echo "$child" >"$RUNTIME/choice.child"
    (
        trap - EXIT INT TERM HUP
        while kill -0 "$owner" 2>/dev/null; do sleep 1; done
        stop_pid "$RUNTIME/choice.child"
        rm -f "$RUNTIME/choice.pid" "$RUNTIME/choice.child"
        rmdir "$RUNTIME/choice.lock" 2>/dev/null || true
        publish 0
    ) &
    guard=$!
    wait "$child" || rc=$?
    child=
    # Only the chooser owns touch; the child has now exited and been reaped.
    exit 0
}
handoff() {
    BIN=$1; FACTORY=$2
    prepare || exec "$FACTORY" start
    mkdir "$RUNTIME/early.lock" || exit 1
    owner=$$; child=; guard=; bridge=
    echo "$owner" >"$RUNTIME/early.pid"
    fallback() {
        [ ! -f "$RUNTIME/early-stop" ] || return 0
        if ! pidof YZ61_UPDATE >/dev/null 2>&1 && ! pidof uirun.sh >/dev/null 2>&1; then
            "$FACTORY" start
        fi
    }
    cleanup() {
        trap - EXIT INT TERM HUP
        if [ -n "$child" ]; then
            kill -TERM "$child" 2>/dev/null || true
            sleep 1
            kill -KILL "$child" 2>/dev/null || true
            wait "$child" 2>/dev/null || true
        fi
        if [ -n "$bridge" ]; then
            kill -TERM "$bridge" 2>/dev/null || true
            sleep 1
            kill -KILL "$bridge" 2>/dev/null || true
            wait "$bridge" 2>/dev/null || true
        fi
        [ -f "$RUNTIME/choice.result" ] || stop_choice
        [ -z "$guard" ] || kill "$guard" 2>/dev/null || true
        rm -f "$RUNTIME/early.pid" "$RUNTIME/early.child" "$RUNTIME/early.bridge"
        rmdir "$RUNTIME/early.lock" 2>/dev/null || true
        fallback
    }
    trap cleanup EXIT
    trap 'exit 1' INT TERM HUP
    # Guard the entire handoff, including a failure while waiting for choice.
    (
        trap - EXIT INT TERM HUP
        while kill -0 "$owner" 2>/dev/null; do sleep 1; done
        stop_choice
        stop_pid "$RUNTIME/early.bridge"
        stop_pid "$RUNTIME/early.child"
        rm -f "$RUNTIME/early.pid" "$RUNTIME/early.child" "$RUNTIME/early.bridge"
        rmdir "$RUNTIME/early.lock" 2>/dev/null || true
        fallback
    ) &
    guard=$!
    [ ! -f "$RUNTIME/early-stop" ] && allowed "$BIN" || { stop_choice; exit 0; }
    if [ -f "$RUNTIME/choice.started" ]; then
        for i in 1 2 3 4 5 6 7 8 9 10; do
            [ ! -f "$RUNTIME/choice.result" ] || break
            sleep 1
        done
    fi
    if [ ! -f "$RUNTIME/choice.result" ]; then stop_choice; exit 0; fi
    decision=$(cat "$RUNTIME/choice.result")
    [ "$decision" = 43 ] && allowed "$BIN" || exit 0
    [ ! -f "$RUNTIME/early-stop" ] || exit 0
    if pidof YZ61_UPDATE >/dev/null 2>&1 || pidof uirun.sh >/dev/null 2>&1; then exit 1; fi
    unset PANEL_PREVIEW_TOUCH_FD
    # Direct metadata client runs only in the new UI, never in the chooser or stock.
    if [ -x "$PERSIST/netease-client" ] && [ -f "$PERSIST/netease.json" ]; then
        "$PERSIST/netease-client" --config "$PERSIST/netease.json" --state-dir "$RUNTIME" </dev/null >"$RUNTIME/netease.log" 2>&1 &
        bridge=$!
        echo "$bridge" >"$RUNTIME/early.bridge"
    fi
    "$BIN" --managed &
    child=$!
    echo "$child" >"$RUNTIME/early.child"
    rc=0; wait "$child" || rc=$?
    child=
    exit "$rc"
}
case "${1:-}" in
allowed) allowed "$2" ;;
choose) choose "$2" ;;
handoff) handoff "$2" "$3" ;;
stop-choice) stop_choice ;;
stop)
    prepare || exit 0
    touch "$RUNTIME/early-stop"
    stop_choice
    stop_pid "$RUNTIME/early.bridge"
    stop_pid "$RUNTIME/early.child"
    stop_pid "$RUNTIME/early.pid"
    ;;
*) exit 1 ;;
esac
