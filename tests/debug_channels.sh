#!/bin/sh
set -eu
compiler=$1
programs=$2
group=${3:-all}
case $group in all|channels|format) ;; *) exit 2 ;; esac
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM
cp "$programs/"*.n "$tmp/"
cd "$tmp"
export N00B_CACHE="${N00B_CACHE:-$tmp/cache}"
export N00B_DIAGNOSTICS=terse
export N00B_DIAGNOSTIC_CODES=true
build() {
    name=$1
    shift
    if ! N00B_CACHE_LOG="$tmp/$name.cache" "$compiler" build --output "$tmp/$name" "$@" debug_consumer.n >"$name.out" 2>"$name.err"; then
        cat "$name.err" >&2
        exit 1
    fi
    if ! "$tmp/$name" >"$name.run.out" 2>"$name.run.err"; then
        cat "$name.run.err" >&2
        exit 1
    fi
    printf 'descriptor\n' > expected.out
    cmp expected.out "$name.run.out"
}
if [ "$group" = all ] || [ "$group" = channels ]; then
    build disabled -D DEBUG_TEST_ENABLED=false
    test ! -s disabled.run.err
    build selected --debug=all,-spam -D DEBUG_TEST_ENABLED=true
    printf 'debug: my_debug: hello\ndebug: my_debug: changed\nordinary\n' > expected.err
    cmp expected.err selected.run.err
fi
if [ "$group" = all ] || [ "$group" = format ]; then
    build formatted --debug=+my_debug --debug-format='%{message}|%{topic}|%{message}' -D DEBUG_TEST_ENABLED=true
    printf 'hello|my_debug|hellochanged|my_debug|changedordinary\n' > expected.err
    cmp expected.err formatted.run.err
    build warm --debug=+my_debug --debug-format='%{message}|%{topic}|%{message}' -D DEBUG_TEST_ENABLED=true
    cmp expected.err warm.run.err
    grep -F "reuse scc debug_provider" warm.cache >/dev/null
fi
if [ "$group" = all ] || [ "$group" = channels ]; then
    printf 'debug("cache", "message")\n' > invalid.n
    reject() {
        message=$1
        shift
        if "$compiler" check "$@" invalid.n >invalid.out 2>invalid.err; then
            printf 'unexpectedly accepted invalid debug configuration\n' >&2
            exit 1
        fi
        if ! grep -F -- "$message" invalid.err >/dev/null; then cat invalid.err >&2; exit 1; fi
        if grep -F 'internal compiler error' invalid.err >/dev/null; then cat invalid.err >&2; exit 1; fi
    }
    reject '--debug-format supports only' --debug-format='%{unknown}'
    reject '--debug requires nonempty' --debug=all,,spam
    printf 'debug(42, "message")\n' > invalid.n
    reject 'the debug topic must be a preprocessor string'
    printf 'debug("cache", 42)\n' > invalid.n
    reject 'is `string`' --debug=cache
    printf 'debug("cache")\n' > invalid.n
    reject 'debug(topic, message) requires two positional arguments'
fi
