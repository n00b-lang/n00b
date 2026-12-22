#!/bin/sh
set -eu

compiler=$1
root=$2
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM

if [ -z "${N00B_CACHE:-}" ]; then
    N00B_CACHE="$tmp/cache"
    export N00B_CACHE
fi

for name in wire eager representations capture foreign static types io hooks gc_image; do
    program="$root/tests/programs/marshal_native/$name.n"
    "$compiler" build --output "$tmp/$name" "$program" \
        >"$tmp/$name.build.out" 2>"$tmp/$name.build.err" || {
        cat "$tmp/$name.build.out" "$tmp/$name.build.err" >&2
        exit 1
    }
    "$tmp/$name" >"$tmp/$name.run.out" 2>"$tmp/$name.run.err"
    grep -qx PASS "$tmp/$name.run.err"
done
echo PASS
