#!/usr/bin/env bash
# Ensure the pinned vcpkg baseline commit exists in VCPKG_ROOT (CI images use
# shallow clones that may not contain the commit referenced by vcpkg.json).
set -euo pipefail

BASELINE=$(python3 -c 'import json; print(json.load(open("vcpkg.json")).get("builtin-baseline", ""))')
if [ -z "$BASELINE" ]; then
  exit 0
fi
if git -C "$VCPKG_ROOT" cat-file -e "${BASELINE}^{commit}" 2>/dev/null; then
  exit 0
fi
git -C "$VCPKG_ROOT" fetch --depth 1 origin "$BASELINE"
