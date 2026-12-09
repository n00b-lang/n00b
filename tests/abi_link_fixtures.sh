#!/bin/sh
set -eu
compiler=$1
reader=$2
src=$3
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM
mkdir -p "$tmp/source" "$tmp/consumer"
cp "$src/tests/programs/abi/roundtrip/"*.n "$tmp/source/"
cp "$tmp/source/main.n" "$tmp/consumer/main.n"
cd "$tmp/source"
if ! "$compiler" library --emit-interface "$tmp/provider.n00bi" --output "$tmp/provider.n00bm" provider.n >"$tmp/library.log" 2>&1; then
    cat "$tmp/library.log" >&2
    exit 1
fi
"$reader" "$tmp/provider.n00bm" '>=2'
rm -rf "$tmp/source"
cd "$tmp/consumer"
if ! "$compiler" build --link-interface "$tmp/provider.n00bi" --output "$tmp/consumer/program" main.n >"$tmp/consumer.log" 2>&1; then
    cat "$tmp/consumer.log" >&2
    exit 1
fi
"$tmp/consumer/program"
