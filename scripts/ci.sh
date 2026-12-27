#!/usr/bin/env bash
# Offline-friendly checks for the loom-serve-voice reference server.
# Uses Bazel (and the workspace-local HRX tool root when present) following
# upstream hrx-system conventions.
set -euo pipefail
cd "$(dirname "$0")/.."

if [ -x /home/stella/media-hub-ws/programs/hrx-system-tools/bin/bazel ]; then
    BAZEL="${BAZEL:-/home/stella/media-hub-ws/programs/hrx-system-tools/bin/bazel}"
else
    BAZEL="${BAZEL:-bazel}"
fi
if command -v clang-format >/dev/null 2>&1; then
    find include src tests -type f \( -name '*.h' -o -name '*.cc' \) -print0 \
        | xargs -0 clang-format --dry-run --Werror
fi
"$BAZEL" test //...
