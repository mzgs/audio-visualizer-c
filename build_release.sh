#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SRC="$ROOT_DIR/main.cpp"
OUT_DIR="$ROOT_DIR/release"
MAC_OUT="$OUT_DIR/mac_arm64/audio-spectrum"
WIN_OUT="$OUT_DIR/windows64/audio-spectrum.exe"

if [[ ! -f "$SRC" ]]; then
  echo "error: source file not found: $SRC" >&2
  exit 1
fi

mkdir -p "$OUT_DIR"
mkdir -p "$OUT_DIR/mac_arm64" "$OUT_DIR/windows64"

echo "Building macOS arm64 binary..."
c++ -O3 -std=c++17 -Wall -Wextra -pedantic \
  -o "$MAC_OUT" "$SRC" -lm -lpthread

build_windows_with_zig() {
  local zig_bin="$1"
  echo "Building Windows x64 binary with Zig: $zig_bin"
  "$zig_bin" c++ -target x86_64-windows-gnu -O3 -std=c++17 -w \
    -o "$WIN_OUT" "$SRC" -lpthread
}

build_windows_with_mingw() {
  local mingw_cxx="$1"
  echo "Building Windows x64 binary with MinGW: $mingw_cxx"
  "$mingw_cxx" -O3 -std=c++17 -Wall -Wextra -pedantic \
    -o "$WIN_OUT" "$SRC" -static -lwinpthread
}

if [[ -n "${ZIG_BIN:-}" && -x "${ZIG_BIN:-}" ]]; then
  build_windows_with_zig "$ZIG_BIN"
elif command -v zig >/dev/null 2>&1; then
  build_windows_with_zig "$(command -v zig)"
elif [[ -x "/tmp/zig-tool/zig" ]]; then
  build_windows_with_zig "/tmp/zig-tool/zig"
elif command -v x86_64-w64-mingw32-g++ >/dev/null 2>&1; then
  build_windows_with_mingw "$(command -v x86_64-w64-mingw32-g++)"
else
  echo "error: no Windows cross-compiler found." >&2
  echo "hint: install Zig, set ZIG_BIN, or install x86_64-w64-mingw32-g++." >&2
  exit 1
fi

echo
echo "Build complete:"
echo "  $MAC_OUT"
echo "  $WIN_OUT"
