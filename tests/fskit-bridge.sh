#!/bin/sh
set -eu
if [ -z "${ICK:-}" ]; then
    echo "ICK must identify the qualified compiler; no fallback compiler" >&2
    exit 2
fi
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
scratch=$(mktemp -d /tmp/appendfat-fskit-XXXXXXXX)
trap 'rm -f "$scratch/append.arena" "$scratch/append.arena.used" "$scratch/append.arena.lock" "$scratch/arena.o" "$scratch/bridge-test"; rmdir "$scratch"' EXIT HUP INT TERM
# Interpose only the arena's fsync calls. The test forwards all calls
# other than the selected fault to the actual filesystem.
"$ICK" -fno-link-libatomic -std=c11 -O2 -Wall -Wextra -Werror -I"$root/lib" \
    -Dfsync=appendfat_test_fsync -c "$root/lib/appendfat_arena.c" -o "$scratch/arena.o"
"$ICK" -fno-link-libatomic -std=c11 -O2 -Wall -Wextra -Werror -I"$root/lib" \
    "$scratch/arena.o" \
    "$root/macos/fskit/AppendFATFSKitExtension/AppendFATBridge.c" \
    "$root/tests/fskit-bridge.c" -o "$scratch/bridge-test"
"$scratch/bridge-test" "$scratch/append.arena"
