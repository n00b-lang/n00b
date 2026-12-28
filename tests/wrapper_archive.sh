#!/bin/sh
set -eu

compiler=$1
programs=$2
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM

export N00B_DIAGNOSTICS=terse
export N00B_DIAGNOSTIC_CODES=true

N00B_CACHE="$tmp/object-emit" N00B_PATH="$programs/wrapping" \
    "$compiler" library --emit-interface "$tmp/cross.n00bi" \
    cross_module_dep.facade >"$tmp/object-emit.out" 2>"$tmp/object-emit.err"
N00B_CACHE="$tmp/object-run" \
    "$compiler" run --link-interface "$tmp/cross.n00bi" \
    "$programs/wrapping/cross_module.n" >"$tmp/object.out" 2>"$tmp/object.err"
test "$(cat "$tmp/object.err")" = ok

N00B_CACHE="$tmp/callback-emit" N00B_PATH="$programs/interfaces" \
    "$compiler" library --emit-interface "$tmp/callback.n00bi" \
    callback_wrapped_dep.facade >"$tmp/callback-emit.out" \
    2>"$tmp/callback-emit.err"
N00B_CACHE="$tmp/callback-no-source" \
    "$compiler" run --link-interface "$tmp/callback.n00bi" \
    "$programs/bitcode/bitcode_callback_wrapped_imported.n" \
    >"$tmp/no-source.out" 2>"$tmp/no-source.err"
test "$(cat "$tmp/no-source.err")" = ok
N00B_CACHE="$tmp/callback-multi" N00B_PATH="$programs/wrapping" \
    "$compiler" run --link-interface "$tmp/callback.n00bi" \
    "$programs/bitcode/bitcode_callback_wrapped_multi.n" \
    >"$tmp/multi.out" 2>"$tmp/multi.err"
test "$(cat "$tmp/multi.err")" = ok
N00B_CACHE="$tmp/callback-run" N00B_PATH="$programs/interfaces" \
    "$compiler" run --link-interface "$tmp/callback.n00bi" \
    "$programs/bitcode/bitcode_callback_wrapped_imported.n" \
    >"$tmp/callback.out" 2>"$tmp/callback.err"
test "$(cat "$tmp/callback.err")" = ok
