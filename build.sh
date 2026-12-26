#!/usr/bin/env bash
# Build LeanStore locally with the debug_coro preset (Linux / macOS).
set -euo pipefail

cd "$(dirname "$0")"

if [[ -z "${VCPKG_ROOT:-}" || ! -f "$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake" ]]; then
  echo "Error: set VCPKG_ROOT to a valid vcpkg installation, e.g.:" >&2
  echo "  export VCPKG_ROOT=/path/to/vcpkg" >&2
  exit 1
fi

if command -v nproc >/dev/null 2>&1; then
  JOBS=$(nproc)
elif command -v sysctl >/dev/null 2>&1; then
  JOBS=$(sysctl -n hw.ncpu)
else
  JOBS=4
fi

cmake --preset debug_coro -DVCPKG_INSTALL_OPTIONS=--no-print-usage
cmake --build build/debug_coro -j "$JOBS"
