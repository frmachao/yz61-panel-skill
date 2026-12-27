#!/usr/bin/env python3
"""Prepare pinned native UI dependencies on macOS arm64."""

import hashlib
from pathlib import Path
import platform
import subprocess
import tarfile

ROOT = Path(__file__).resolve().parents[1]
LOCAL = ROOT / ".tools"
ZIG_VERSION = "0.14.1"
ZIG_SHA = "39f3dc5e79c22088ce878edc821dedb4ca5a1cd9f5ef915e9b3cc3053e8faefa"
LVGL_COMMIT = "7f07a129e8d77f4984fff8e623fd5be18ff42e74"
CJSON_HASHES = {
    "cJSON.c": "75c51de8fa40ac9d7a99319c6330719bd692eb81c0a869265f3d4c682533f9b9",
    "cJSON.h": "0578cc29132912edbc88f83207a8fc76e5db3db0605497e909a9384ef3cc474b",
    "LICENSE": "a36dda207c36db5818729c54e7ad4e8b0c6fba847491ba64f372c1a2037b6d5c",
}


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def fetch(url, destination, digest):
    if destination.exists():
        if sha(destination) != digest:
            raise RuntimeError(f"Existing dependency has an unexpected digest: {destination.name}")
        return
    destination.parent.mkdir(parents=True, exist_ok=True)
    part = destination.with_name(destination.name + ".part")
    subprocess.run(["curl", "--fail", "--location", "--retry", "2", "--silent", "--show-error",
                    url, "-o", str(part)], check=True)
    if sha(part) != digest:
        part.unlink()
        raise RuntimeError(f"Downloaded dependency failed SHA-256: {destination.name}")
    part.replace(destination)


def main():
    if platform.system() != "Darwin" or platform.machine() != "arm64":
        raise RuntimeError("This host toolchain is pinned to macOS arm64")
    zig = LOCAL / f"zig-aarch64-macos-{ZIG_VERSION}"
    if not (zig / "zig").exists():
        archive = LOCAL / "downloads" / f"zig-aarch64-macos-{ZIG_VERSION}.tar.xz"
        fetch(f"https://ziglang.org/download/{ZIG_VERSION}/{archive.name}?download=1", archive, ZIG_SHA)
        with tarfile.open(archive) as source:
            source.extractall(LOCAL, filter="data")
    version = subprocess.check_output([str(zig / "zig"), "version"], text=True).strip()
    if version != ZIG_VERSION:
        raise RuntimeError("Installed Zig version mismatch")
    lvgl = LOCAL / "src/lvgl"
    if not lvgl.exists():
        lvgl.parent.mkdir(parents=True, exist_ok=True)
        subprocess.run(["git", "clone", "--filter=blob:none", "--no-checkout",
                        "https://github.com/lvgl/lvgl.git", str(lvgl)], check=True)
        subprocess.run(["git", "-C", str(lvgl), "checkout", "--detach", LVGL_COMMIT], check=True)
    actual = subprocess.check_output(["git", "-C", str(lvgl), "rev-parse", "HEAD"], text=True).strip()
    if actual != LVGL_COMMIT:
        raise RuntimeError("Existing LVGL checkout has an unexpected revision")
    for name, digest in CJSON_HASHES.items():
        fetch(f"https://raw.githubusercontent.com/DaveGamble/cJSON/v1.7.18/{name}",
              LOCAL / "src/cjson" / name, digest)
    print("Native dependencies verified: Zig 0.14.1, LVGL 9.2.2, cJSON 1.7.18.")


if __name__ == "__main__":
    main()
