#!/usr/bin/env python3
"""Bootstrap the pinned Go compiler for the tested Apple Silicon build host."""
import hashlib
import os
from pathlib import Path
import platform
import shutil
import subprocess
import tarfile

ROOT = Path(__file__).resolve().parents[1]
VERSION = "1.27.5"
NAME = f"go{VERSION}.darwin-arm64.tar.gz"
SHA256 = "fc3e42ad253316ca380b8c79650e5949a2070035240bcba14020400eef19d2b0"


def main():
    if (platform.system(), platform.machine()) != ("Darwin", "arm64"):
        raise SystemExit("The build workflow is verified on Apple Silicon macOS")
    for tool in ("git", "cmake", "curl"):
        if not shutil.which(tool):
            raise SystemExit(f"Install the host dependency: {tool}")
    destination = ROOT / ".tools" / f"go{VERSION}"
    executable = destination / "go/bin/go"
    if not executable.is_file():
        destination.mkdir(parents=True, exist_ok=True)
        archive = destination / NAME
        subprocess.run(["curl", "--fail", "--location", "--silent", "--show-error",
                        f"https://go.dev/dl/{NAME}", "-o", archive], check=True)
        if hashlib.sha256(archive.read_bytes()).hexdigest() != SHA256:
            raise SystemExit("Downloaded Go archive has an unexpected SHA-256")
        with tarfile.open(archive, "r:gz") as source:
            source.extractall(destination, filter="data")
        archive.unlink()
    version = subprocess.check_output([executable, "version"], text=True,
                                      env={**os.environ, "GOROOT": str(destination / "go"), "GOTOOLCHAIN": "local"})
    if not version.startswith(f"go version go{VERSION} darwin/arm64"):
        raise SystemExit("Installed Go has an unexpected version")
    print("Pinned Go compiler is ready")


if __name__ == "__main__":
    main()
