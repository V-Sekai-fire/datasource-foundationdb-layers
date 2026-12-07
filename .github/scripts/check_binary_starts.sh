#!/usr/bin/env bash
# check_binary_starts.sh <binary> -- a built netphys binary loads and starts.
# It has no --help, so it runs bare: a cluster or server that is absent makes it exit or time out, which is
# fine. A missing library, or exit 126 or 127, means the binary or one of its libraries does not load.
set -euo pipefail
binary="$1"
readelf -d "$binary" | grep -E 'NEEDED|RUNPATH'
if LD_TRACE_LOADED_OBJECTS=1 "$binary" | grep -q 'not found'; then exit 1; fi
status=0
timeout 20 "$binary" </dev/null >/dev/null 2>&1 || status=$?
echo "$binary exited with $status"
if [ "$status" = 126 ] || [ "$status" = 127 ]; then exit 1; fi
