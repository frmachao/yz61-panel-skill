"""Common USB transport and YZ61 V3.2 device checks."""
import os
from pathlib import Path
import shutil
import subprocess

ROOT = Path(__file__).resolve().parents[1]
ADB = os.environ.get("PANEL_ADB") or (
    str(ROOT / ".tools/platform-tools/adb")
    if (ROOT / ".tools/platform-tools/adb").is_file()
    else shutil.which("adb") or "adb"
)


def run_adb(*args, timeout=30):
    return subprocess.check_output([ADB, "-d", *args], timeout=timeout)


def shell(command):
    return run_adb("shell", command).decode(errors="replace").strip()


def require_panel():
    # Keep outputs limited to compatibility fields. Never enumerate account or
    # network data. -d also refuses to pick between multiple USB devices.
    cpu = shell("cat /proc/cpuinfo")
    fields = dict(tuple(part.strip() for part in line.split(":", 1))
                  for line in cpu.splitlines() if ":" in line)
    if (fields.get("system type") != "turnright" or
            "Ingenic Xburst" not in fields.get("cpu model", "") or
            "mips32r2" not in fields.get("isa", "").split()):
        raise RuntimeError("CPU fingerprint does not match the probed YZ61 V3.2")
    if shell("uname -r") != "3.10.14" or shell("id -u") != "0":
        raise RuntimeError("Expected the factory Linux 3.10.14 and existing root USB ADB")
    geometry = shell("cat /sys/class/graphics/fb0/virtual_size "
                     "/sys/class/graphics/fb0/bits_per_pixel /sys/class/graphics/fb0/stride").split()
    if geometry not in (["960,480", "32", "1920"], ["480,480", "32", "1920"]):
        raise RuntimeError("Unexpected framebuffer layout")
    ready = shell("""
        grep -Eq '(^| )root=ubi0:system( |$)' /proc/cmdline &&
        test -c /dev/input/event0 &&
        test -r /usr/lib/fonts/PingFang-Regular.ttf &&
        test -w /usr/data && test -w /etc/init.d &&
        test ! -s /usr/data/OTA_ACTION && test ! -s /usr/data/UPDATE_RET || exit 1
        for p in /usr/data/sys/yz61_update /mnt/sdcard/sys; do
            if test -f "$p" && test -s "$p"; then exit 1; fi
            if test -d "$p" && test -n "$(ls -A "$p" 2>/dev/null)"; then exit 1; fi
        done
        echo PANEL_READY
    """)
    if ready != "PANEL_READY":
        raise RuntimeError("Recovery/update mode or required factory paths are unavailable")
