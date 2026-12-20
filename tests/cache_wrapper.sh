#!/bin/sh
set -eu

compiler="$1/n00b"
programs="$2/programs/cache_wrapper"
tmp=$(mktemp -d)
preserve_failure() {
    status=$?
    trap - EXIT HUP INT TERM
    if test "$status" -ne 0; then
        printf 'cache-wrapper failure artifacts: %s\n' "$tmp" >&2
        for stderr in "$tmp"/*.stderr; do
            if test -s "$stderr"; then
                printf '\n--- %s ---\n' "$stderr" >&2
                cat "$stderr" >&2
            fi
        done
    else
        rm -rf "$tmp"
    fi
    exit "$status"
}
trap preserve_failure EXIT HUP INT TERM
export N00B_DIAGNOSTIC_CODES=1 N00B_DIAGNOSTICS=terse
export N00B_CACHE="$tmp/cache"
export N00B_CACHE_LOG="$tmp/cache.log"
unset N00B_NO_OBJECT_CACHE

build_and_run() {
    label="$1"
    source="$2"
    expected="$3"
    "$compiler" build "$programs/$source.n" -o "$tmp/$label" >"$tmp/$label.stdout" 2>"$tmp/$label.stderr"
    "$tmp/$label" >"$tmp/$label.output" 2>&1
    printf '%s' "$expected" | diff - "$tmp/$label.output"
}

build_and_run cold first first
build_and_run warm first first
grep -q 'reuse scc .*sys.internal.locks' "$tmp/cache.log"
build_and_run changed second second
grep -q 'reuse scc .*sys.internal.locks' "$tmp/cache.log"
export N00B_PATH="$programs"
build_and_run forms-cold forms_main forms
build_and_run forms-warm forms_main forms
grep -q 'reuse scc forms$' "$tmp/cache.log"
: >"$tmp/cache.log"
build_and_run forms-unseen forms_unseen unseen
grep -q 'reuse scc forms$' "$tmp/cache.log"
! grep -q 'source fallback forms' "$tmp/cache.log"
: >"$tmp/cache.log"
build_and_run forms-fallback forms_fallback fallback
grep -q 'source fallback forms' "$tmp/cache.log"
grep -q 'store scc forms$' "$tmp/cache.log"
! grep -Eq 'N00B-I0001|N00B-B0021' "$tmp/forms-fallback.stderr"
: >"$tmp/cache.log"
build_and_run lock-fallback locks_fallback lock-fallback
grep -q 'source fallback sys.internal.locks' "$tmp/cache.log"
grep -q 'store scc .*sys.internal.locks' "$tmp/cache.log"
! grep -Eq 'N00B-I0001|N00B-B0021' "$tmp/lock-fallback.stderr"
