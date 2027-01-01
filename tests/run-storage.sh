#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
build_dir=$(mktemp -d "${TMPDIR:-/tmp}/sim-storage.XXXXXX")
trap 'rm -rf "$build_dir"' EXIT
c++ -std=c++20 -Wall -Wextra -Wno-unused-parameter -Isrc \
  tests/storage-rmdir.cpp src/HalStorage.cpp src/SimWin32.cpp \
  -o "$build_dir/storage-rmdir"
mkdir "$build_dir/sd"
CROSSPOINT_SIM_SD="$build_dir/sd" "$build_dir/storage-rmdir"
