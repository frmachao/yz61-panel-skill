#!/bin/sh
# Cross-build the pinned Go backend for the YZ61 X1830 (MIPS32r2, soft float).
set -eu
project_root="$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)"
go_root="$(python3 "$project_root/tools/bootstrap-host.py" --print-go-root)"
go_bin="$go_root/bin/go"
[ -x "$go_bin" ] || { echo "Missing pinned Go 1.27.5 toolchain" >&2; exit 1; }
mkdir -p "$project_root/.tools/build"
cd "$project_root/tools/netease-client"
GOROOT="$go_root" PATH="$go_root/bin:$PATH" \
  GOOS=linux GOARCH=mipsle GOMIPS=softfloat GOTOOLCHAIN=local \
  GOCACHE="$project_root/.tools/go-cache" \
  "$go_bin" build -trimpath -ldflags '-s -w' \
  -o "$project_root/.tools/build/netease-client" .
