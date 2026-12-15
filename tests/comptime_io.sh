#!/bin/sh
set -eu
compiler=$1
program=$2
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM
cp "$program" "$tmp/io.n"
cd "$tmp"
if ! "$compiler" build --output "$tmp/io.bin" io.n >build.out 2>build.err; then
    cat build.err >&2
    exit 1
fi
grep -F 'comptime-only' build.err >/dev/null
grep -F 'helper-ct' build.err >/dev/null
if grep -F 'ticked' build.err >/dev/null; then
    echo 'argument output leaked into the comptime pass' >&2
    exit 1
fi
if grep -F 'stdout-top' build.err >/dev/null; then
    echo 'stdout leaked into the comptime pass' >&2
    exit 1
fi
if grep -F 'runtime-only' build.err >/dev/null; then
    echo 'runtime block ran at comptime' >&2
    exit 1
fi
"$tmp/io.bin" >run.out 2>run.err
printf 'ticked\nruntime-only\nmain\n' > expected.err
cmp expected.err run.err
printf 'stdout-top\n' > expected.out
cmp expected.out run.out
