#!/usr/bin/env bash
# CI images ship a shallow vcpkg clone that may be older than the pinned
# builtin-baseline in vcpkg.json (missing both the baseline commit and the
# matching version database). Fetch and check out that commit, then restore
# the custom Linux triplets baked into the image.
set -euo pipefail

BASELINE=$(python3 -c 'import json; print(json.load(open("vcpkg.json")).get("builtin-baseline", ""))')
if [ -z "$BASELINE" ]; then
  exit 0
fi
if [ "$(git -C "$VCPKG_ROOT" rev-parse HEAD)" = "$BASELINE" ]; then
  exit 0
fi

git -C "$VCPKG_ROOT" fetch --depth 1 origin "$BASELINE"
git -C "$VCPKG_ROOT" checkout -f FETCH_HEAD

if [ -f "$VCPKG_ROOT/triplets/x64-linux.cmake" ] && [ ! -f "$VCPKG_ROOT/triplets/x64-linux-static.cmake" ]; then
  mv "$VCPKG_ROOT/triplets/x64-linux.cmake" "$VCPKG_ROOT/triplets/x64-linux-static.cmake"
fi
cp docker/vcpkg-triplets/*.cmake "$VCPKG_ROOT/triplets/"
"$VCPKG_ROOT/bootstrap-vcpkg.sh" -disableMetrics
