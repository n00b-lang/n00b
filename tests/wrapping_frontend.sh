#!/bin/sh
set -eu
compiler=$1
src=$2
shift 2
tmp=$(mktemp -d)
if [ "${N00B_KEEP_TEST_TMP:-0}" = 1 ]; then
    printf 'wrapping artifacts: %s\n' "$tmp"
else
    trap 'rm -rf "$tmp"' EXIT HUP INT TERM
fi
export N00B_CACHE="${N00B_CACHE:-$src/build/n00b-cache}"
python3 "$src/tests/wrapping_cases.py" "$compiler" "$src/tests/programs/wrapping" "$tmp" "$@"
