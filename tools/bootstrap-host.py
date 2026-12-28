#!/usr/bin/env python3
"""Bootstrap a pinned Go compiler from official host-specific releases."""
import argparse
import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import tarfile

from host_platform import host_ids

ROOT = Path(__file__).resolve().parents[1]
VERSION = "1.27.5"
# https://go.dev/dl/?mode=json — go1.27.5 official archives
SHA256 = {
    ("darwin", "arm64"): "fc3e42ad253316ca380b8c79650e5949a2070035240bcba14020400eef19d2b0",
    ("darwin", "amd64"): "830cfc7aa9cac957f03908131bee2a0e0e5d5b22f1596e2b5dcdd8740e1ee597",
    ("linux", "arm64"): "6646f0fca41f88090aef3ebbfc2b93a80b33c329f16f8a140302809eea0ebbdb",
    ("linux", "amd64"): "174b28eaedab04ef98bf14ee72d24122d14f66fcde618c76028b61d9f88fff91",
}


def correct_version(root, go_os, go_arch):
    try:
        version = subprocess.check_output(
            [str(root / "bin/go"), "version"], text=True, stderr=subprocess.DEVNULL,
            env={**os.environ, "GOROOT": str(root), "GOTOOLCHAIN": "local"}
        ).strip()
    except (OSError, subprocess.CalledProcessError):
        return False
    return version == f"go version go{VERSION} {go_os}/{go_arch}"


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--print-go-root", action="store_true", help="print verified Go root for build scripts")
    args = parser.parse_args()
    go_os, go_arch, _ = host_ids()
    for tool in ("git", "cmake", "curl"):
        if not shutil.which(tool):
            raise SystemExit(f"Install the host dependency: {tool}")
    destination = ROOT / ".tools" / f"go{VERSION}-{go_os}-{go_arch}"
    go_root = destination / "go"
    legacy = ROOT / ".tools" / f"go{VERSION}" / "go"
    # Preserve existing verified Apple Silicon caches; new downloads are host-specific.
    if not go_root.exists() and correct_version(legacy, go_os, go_arch):
        go_root = legacy
    elif not go_root.exists():
        destination.mkdir(parents=True, exist_ok=True)
        name = f"go{VERSION}.{go_os}-{go_arch}.tar.gz"
        archive = destination / (name + ".part")
        subprocess.run(["curl", "--fail", "--location", "--retry", "2", "--silent", "--show-error",
                        f"https://go.dev/dl/{name}", "-o", str(archive)], check=True)
        with archive.open("rb") as source:
            digest = hashlib.file_digest(source, "sha256").hexdigest()
        if digest != SHA256[go_os, go_arch]:
            archive.unlink()
            raise SystemExit("Downloaded Go archive has an unexpected SHA-256")
        with tarfile.open(archive, "r:gz") as source:
            source.extractall(destination, filter="data")
        archive.unlink()
    if not correct_version(go_root, go_os, go_arch):
        raise SystemExit(f"Installed Go version/architecture mismatch: {go_root}")
    print(go_root if args.print_go_root else f"Pinned Go {VERSION} compiler is ready ({go_os}/{go_arch})")


if __name__ == "__main__":
    main()
