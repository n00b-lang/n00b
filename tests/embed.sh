#!/bin/sh
set -eu

N00B=$1
SRC=$2
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT HUP INT TERM

N00B_PATH="$SRC/tests/programs/embed" N00B_CACHE="$TMP/generator-cache" \
    "$N00B" build "$SRC/tests/programs/embed/generate.n" -o "$TMP/generate"
(
    cd "$TMP"
    "$TMP/generate"
)
for name in words.marshal strings.marshal nodes.marshal enums.marshal variants.marshal object.marshal two_roots.marshal no_stop.marshal no_types.marshal raw.bin; do
    cmp "$TMP/$name" "$SRC/tests/programs/embed/data/$name"
done

N00B_PATH="$SRC/tests/programs/embed" N00B_CACHE="$TMP/direct-cache" \
    "$N00B" build "$SRC/tests/programs/embed/direct.n" -o "$TMP/direct"
[ "$("$TMP/direct" 2>&1)" = "PASS" ]

mkdir "$TMP/cache-case"
cp "$SRC/tests/programs/embed/cache_main.n" "$TMP/cache-case/main.n"
printf '\001' > "$TMP/cache-case/raw.bin"
N00B_CACHE="$TMP/cache-case/cache" "$N00B" build "$TMP/cache-case/main.n" \
    -o "$TMP/cache-case/test"
[ "$("$TMP/cache-case/test" 2>&1)" = "ONE" ]
printf '\002' > "$TMP/cache-case/raw.bin"
N00B_CACHE="$TMP/cache-case/cache" "$N00B" build "$TMP/cache-case/main.n" \
    -o "$TMP/cache-case/test"
[ "$("$TMP/cache-case/test" 2>&1)" = "TWO" ]

printf 'PASS\n'
