#!/bin/sh
set -u

compiler="$1/n00b"
programs="$2/programs/cache_mixed"
llvm=$(sed -n 's/^LLVM_BINDIR := //p' "$1/config.mk")
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM
export N00B_DIAGNOSTIC_CODES=1 N00B_DIAGNOSTICS=terse
export N00B_PATH="$programs"
unset N00B_NO_OBJECT_CACHE

image() {
    "$llvm/llvm-objdump" -s "$1" | awk '
        /^Contents of section / {
            keep = $0 !~ /\.note\.gnu\.build-id|\.buildid:|\.debug_|__DWARF|\.gnu_debuglink/
        }
        /file format/ { next }
        keep'
    "$llvm/llvm-nm" -P "$1" | LC_ALL=C sort
}

run() {
    out="$tmp/$1"
    mkdir -p "$out"
    "$compiler" build "$2" -o "$out/program" >"$out/stdout" 2>"$out/diagnostics"
    echo "status $?" >>"$out/diagnostics"
    [ -f "$out/program" ] && image "$out/program" >"$out/image"
}

N00B_NO_OBJECT_CACHE=1 N00B_CACHE="$tmp/off" run cold "$programs/main.n"
N00B_CACHE="$tmp/cache" run warm "$programs/main.n"
N00B_CACHE="$tmp/cache" run rewarmed "$programs/main.n"
[ -s "$tmp/cold/image" ] && [ -s "$tmp/warm/image" ] \
    && [ -s "$tmp/rewarmed/image" ] || exit 1
diff -rq "$tmp/cold" "$tmp/warm"
diff -rq "$tmp/cold" "$tmp/rewarmed"
"$tmp/rewarmed/program"
