#!/bin/sh
set -eu

compiler=$1
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM

cat >"$tmp/input" <<'EOF'
func f() -> int {
    return 41 + 1
}
func g() -> int:
    raw_debug("g ran\n")
    return 2

var a = (f() +
  g())
var s = "abc
zz()
raw_debug("last line\n")
/exit
EOF
status=0
"$compiler" repl <"$tmp/input" >"$tmp/out" 2>&1 || status=$?
for expected in \
    '^exiting\.\.\.$' \
    'error[^:]*: unterminated string' \
    '^<repl>:10:1: error[^:]*: cannot find `zz`' \
    '^last line$'; do
    if ! grep -q "$expected" "$tmp/out"; then
        echo "no output line matches: $expected" >&2
        cat "$tmp/out" >&2
        exit 1
    fi
done
runs=2
if test -e "$(dirname "$compiler")/libn00b-abi-runtime-jit.so"; then
    runs=1
fi
if test "$(grep -c '^g ran$' "$tmp/out")" != "$runs"; then
    echo "the line that calls g should run $runs time(s)" >&2
    cat "$tmp/out" >&2
    exit 1
fi
if test "$status" != 0; then
    echo "repl exited with $status" >&2
    cat "$tmp/out" >&2
    exit 1
fi
