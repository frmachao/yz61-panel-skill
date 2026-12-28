#!/usr/bin/env python3
"""Prepare pinned native UI dependencies on supported hosts."""

import hashlib
from pathlib import Path
import subprocess
import tarfile
from host_platform import host_ids

ROOT = Path(__file__).resolve().parents[1]
LOCAL = ROOT / ".tools"
ZIG_VERSION = "0.14.1"
# https://ziglang.org/download/index.json — Zig 0.14.1 official archives
ZIG_SHA = {
    "aarch64-macos": "39f3dc5e79c22088ce878edc821dedb4ca5a1cd9f5ef915e9b3cc3053e8faefa",
    "x86_64-macos": "b0f8bdfb9035783db58dd6c19d7dea89892acc3814421853e5752fe4573e5f43",
    "aarch64-linux": "f7a654acc967864f7a050ddacfaa778c7504a0eca8d2b678839c21eea47c992b",
    "x86_64-linux": "24aeeec8af16c381934a6cd7d95c807a8cb2cf7df9fa40d359aa884195c4716c",
}
LVGL_COMMIT = "7f07a129e8d77f4984fff8e623fd5be18ff42e74"
CJSON_HASHES = {
    "cJSON.c": "75c51de8fa40ac9d7a99319c6330719bd692eb81c0a869265f3d4c682533f9b9",
    "cJSON.h": "0578cc29132912edbc88f83207a8fc76e5db3db0605497e909a9384ef3cc474b",
    "LICENSE": "a36dda207c36db5818729c54e7ad4e8b0c6fba847491ba64f372c1a2037b6d5c",
}


def sha(path):
    with path.open("rb") as source:
        return hashlib.file_digest(source, "sha256").hexdigest()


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
    _, _, host = host_ids()
    zig = LOCAL / f"zig-{host}-{ZIG_VERSION}"
    if not (zig / "zig").exists():
        archive = LOCAL / "downloads" / f"zig-{host}-{ZIG_VERSION}.tar.xz"
        fetch(f"https://ziglang.org/download/{ZIG_VERSION}/{archive.name}?download=1", archive, ZIG_SHA[host])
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
