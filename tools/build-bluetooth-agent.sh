#!/bin/sh
set -eu
project_root="$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)"
go_root="$(python3 "$project_root/tools/bootstrap-host.py" --print-go-root)"
mkdir -p "$project_root/.tools/build"
cd "$project_root/tools/bluetooth-agent"
GOROOT="$go_root" GOOS=linux GOARCH=mipsle GOMIPS=softfloat GOTOOLCHAIN=local CGO_ENABLED=0 \
  GOCACHE="$project_root/.tools/go-cache" "$go_root/bin/go" build -trimpath -ldflags '-s -w' \
  -o "$project_root/.tools/build/bluetooth-agent" .
