#!/bin/sh
set -eu
compiler=$1
program=$2
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM
if ! "$compiler" lower --dump-ir "$program" >"$tmp/ir" 2>"$tmp/diagnostics"; then
    cat "$tmp/diagnostics" >&2
    exit 1
fi
if awk '/^  func @check_type_only_probe/ { inside = 1 }
        inside && /^  }/ { inside = 0 }
        inside && / = alloc / { found = 1 }
        END { exit !found }' "$tmp/ir"; then
    echo 'type-only reflection allocated runtime storage' >&2
    exit 1
fi
