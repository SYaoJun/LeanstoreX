#!/usr/bin/env bash
# CI images ship a shallow vcpkg clone that may be older than the pinned
# builtin-baseline in vcpkg.json. vcpkg versioning needs full history (it reads
# historical port trees), so unshallow the clone, check out the baseline commit,
# and restore the custom Linux triplets baked into the image.
set -euo pipefail

# libunwind built from the pinned vcpkg baseline needs autoconf-archive, which
# is missing from the prebuilt CI Docker image.
if command -v apt-get >/dev/null 2>&1; then
  apt-get update -qq
  apt-get install -y -qq autoconf autoconf-archive automake libtool
fi

BASELINE=$(python3 -c 'import json; print(json.load(open("vcpkg.json")).get("builtin-baseline", ""))')
if [ -z "$BASELINE" ]; then
  exit 0
fi
if [ "$(git -C "$VCPKG_ROOT" rev-parse HEAD)" = "$BASELINE" ] && \
   [ "$(git -C "$VCPKG_ROOT" rev-parse --is-shallow-repository)" = "false" ]; then
  exit 0
fi

if [ "$(git -C "$VCPKG_ROOT" rev-parse --is-shallow-repository)" = "true" ]; then
  git -C "$VCPKG_ROOT" fetch --unshallow origin
elif ! git -C "$VCPKG_ROOT" cat-file -e "${BASELINE}^{commit}" 2>/dev/null; then
  git -C "$VCPKG_ROOT" fetch origin "$BASELINE"
fi
git -C "$VCPKG_ROOT" checkout -f "$BASELINE"

if [ -f "$VCPKG_ROOT/triplets/x64-linux.cmake" ] && [ ! -f "$VCPKG_ROOT/triplets/x64-linux-static.cmake" ]; then
  mv "$VCPKG_ROOT/triplets/x64-linux.cmake" "$VCPKG_ROOT/triplets/x64-linux-static.cmake"
fi
cp docker/vcpkg-triplets/*.cmake "$VCPKG_ROOT/triplets/"
"$VCPKG_ROOT/bootstrap-vcpkg.sh" -disableMetrics
