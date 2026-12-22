#!/bin/sh
set -eu

compiler=$1
program_dir=$2
part=$3
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM

case $part in
runtime)
    if N00B_DIAGNOSTIC_CODES=1 "$compiler" build --native --generic --output "$tmp/conflict" \
        "$program_dir/bitcode_generic.n" >"$tmp/conflict.out" 2>&1; then
        echo 'conflicting CPU options unexpectedly accepted' >&2
        exit 1
    fi
    grep -q -- 'error N00B-B0015: `--native` and `--generic` cannot be used together' \
        "$tmp/conflict.out"
    N00B_PATH="$program_dir" "$compiler" build --generic --verify-analyses \
        --output "$tmp/generic" "$program_dir/bitcode_generic.n"
    "$tmp/generic"
    "$compiler" build --output "$tmp/narrowed_global_field" \
        "$program_dir/bitcode_narrowed_global_field.n"
    "$tmp/narrowed_global_field"
    "$compiler" build --output "$tmp/generic_finalizer_probe" \
        "$program_dir/bitcode_generic_finalizer_probe.n"
    "$tmp/generic_finalizer_probe"
    ;;
litmod)
    N00B_PATH="$program_dir:$program_dir/.." \
        "$compiler" build --output "$tmp/litmod_suite" \
        "$program_dir/bitcode_litmod_suite.n"
    "$tmp/litmod_suite" 2>"$tmp/litmod_declaration.out"
    test "$(cat "$tmp/litmod_declaration.out")" = \
        'hello|world|123|2a|1.5|last'
    ;;
*)
    echo "unknown part $part" >&2
    exit 2
    ;;
esac
