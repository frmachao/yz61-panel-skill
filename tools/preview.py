#!/usr/bin/env python3
"""Start a bounded client preview on the connected YZ61 MIPS panel."""

import argparse
import json
import subprocess

from device_common import ADB, ROOT, require_panel, require_panel_binary, require_panel_hardware
REMOTE = "/tmp/panel-client"


def adb(*arguments):
    return subprocess.run(
        [str(ADB), "-d", *arguments], capture_output=True, check=True, timeout=30
    )


def start_detached(seconds):
    # Redirect all descriptors and use a separate session so USB disconnects
    # cannot deliver the ADB terminal's hangup to the preview.
    command = f"""
        command -v setsid >/dev/null || exit 1
        cd {REMOTE} || exit 1
        setsid ./preview.sh {seconds} </dev/null > detached.log 2>&1 &
        for attempt in 1 2 3 4 5; do
            if [ -s preview.pid ] && pidof panel-client >/dev/null &&
                grep -q '^Panel UI ready' detached.log; then
                echo PREVIEW_READY
                exit 0
            fi
            sleep 1
        done
        exit 1
    """
    result = adb("shell", command)
    if b"PREVIEW_READY" not in result.stdout.splitlines():
        raise RuntimeError(f"Panel did not report readiness. See {REMOTE}/detached.log")
    print(f"Panel preview is running independently for {seconds} seconds.", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--seconds", type=int, default=60)
    parser.add_argument("--detach", action="store_true", help="Keep the preview running after USB disconnects")
    args = parser.parse_args()
    if not 5 <= args.seconds <= 1800:
        parser.error("--seconds must be between 5 and 1800")
    require_panel()
    require_panel_hardware()
    require_panel_binary(ROOT / ".tools/build/native/panel-client")
    (ROOT / "work").mkdir(mode=0o700, exist_ok=True)

    adb("shell", "mkdir -p /tmp/panel-client")
    active = adb("shell", f"""
        preview_pid=$(cat {REMOTE}/preview.pid 2>/dev/null)
        if {{ [ -n "$preview_pid" ] && kill -0 "$preview_pid" 2>/dev/null; }} ||
            pidof panel-client >/dev/null; then
            echo PREVIEW_ACTIVE
        fi
    """)
    if b"PREVIEW_ACTIVE" in active.stdout.splitlines():
        raise RuntimeError("An existing preview is running; exit it before starting another")
    for source, destination in [
        (ROOT / ".tools/build/native/panel-client", "/tmp/panel-client/panel-client"),
        (ROOT / "native/preview.sh", "/tmp/panel-client/preview.sh"),
    ]:
        adb("push", str(source), destination + ".new")
        adb("shell", f"mv {destination}.new {destination}")

    existing = adb("shell", "test -f /tmp/panel-client/state.json; echo $?")
    if existing.stdout.strip() != b"0":
        state = ROOT / "work/initial-state.json"
        state.parent.mkdir(exist_ok=True)
        state.write_text(json.dumps({
            "status": "unconfigured",
            "message": "网易云音乐需连接登录服务",
        }, ensure_ascii=False))
        adb("push", str(state), "/tmp/panel-client/state.json")

    adb("shell", "chmod 755 /tmp/panel-client/panel-client /tmp/panel-client/preview.sh")
    if args.detach:
        start_detached(args.seconds)
        return
    print(f"Running preview for {args.seconds} seconds. The Qt screen resumes on exit.", flush=True)
    with (ROOT / "work/preview.log").open("wb") as log:
        subprocess.run(
            [str(ADB), "-d", "shell", f"/tmp/panel-client/preview.sh {args.seconds}"],
            stdout=log, stderr=subprocess.STDOUT, check=True, timeout=args.seconds + 30,
        )


if __name__ == "__main__":
    try:
        main()
    except (OSError, RuntimeError, subprocess.SubprocessError) as error:
        raise SystemExit(f"Preview stopped: {error}") from None
