#!/bin/sh
set -eu

compiler=$1
program=$2
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM

for mode in boxed boxed-release; do
    flags=--no-specialize
    if test "$mode" = boxed-release; then flags="--release --no-specialize"; fi
    if ! "$compiler" build $flags --output "$tmp/$mode" "$program" \
        >"$tmp/$mode.compile.out" 2>"$tmp/$mode.compile.err"; then
        cat "$tmp/$mode.compile.out" "$tmp/$mode.compile.err" >&2
        exit 1
    fi
    if ! "$tmp/$mode" >"$tmp/$mode.stdout" 2>"$tmp/$mode.stderr"; then
        echo "$mode run failed" >&2
        cat "$tmp/$mode.stdout" "$tmp/$mode.stderr" >&2
        exit 1
    fi
done
