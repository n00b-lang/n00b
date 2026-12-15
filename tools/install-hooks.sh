#!/usr/bin/env bash
set -euo pipefail

ROOT=$(git rev-parse --show-toplevel 2>/dev/null || jj root 2>/dev/null)
HOOKS_DIR="$ROOT/.git/hooks"
SOURCE_DIR="$ROOT/tools/hooks"

installed=0
for hook in "$SOURCE_DIR"/*; do
    [ -f "$hook" ] || continue
    name=$(basename "$hook")
    cp "$hook" "$HOOKS_DIR/$name"
    chmod +x "$HOOKS_DIR/$name"
    printf 'installed %s\n' "$name"
    installed=$((installed + 1))
done

if [ "$installed" -eq 0 ]; then
    printf 'no hooks found in %s\n' "$SOURCE_DIR" >&2
    exit 1
fi
