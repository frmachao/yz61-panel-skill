#!/bin/sh
set -eu
project_root="$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)"
cd "$project_root"
python3 tools/native-deps.py
cmake -S native -B .tools/build/native \
  -DCMAKE_TOOLCHAIN_FILE="$project_root/native/mips-toolchain.cmake" \
  -DCMAKE_BUILD_TYPE=MinSizeRel
cmake --build .tools/build/native -j6
