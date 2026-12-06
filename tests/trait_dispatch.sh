#!/bin/sh
set -eu

compiler=$1
program=$2
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM

if ! "$compiler" build --no-specialize --output "$tmp/boxed" "$program" \
    >"$tmp/boxed.compile.out" 2>"$tmp/boxed.compile.err"; then
    cat "$tmp/boxed.compile.out" "$tmp/boxed.compile.err" >&2
    exit 1
fi
if ! "$tmp/boxed" >"$tmp/boxed.stdout" 2>"$tmp/boxed.stderr"; then
    echo "boxed trait run failed" >&2
    cat "$tmp/boxed.stdout" "$tmp/boxed.stderr" >&2
    exit 1
fi
