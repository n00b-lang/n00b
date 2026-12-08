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
    return 2

var a = (f() +
  g())
var s = "abc
zz()
/exit
EOF
status=0
"$compiler" repl <"$tmp/input" >"$tmp/out" 2>&1 || status=$?
for expected in \
    '^exiting\.\.\.$' \
    'error[^:]*: unterminated string' \
    '^<repl>:9:1: error[^:]*: cannot find `zz`'; do
    if ! grep -q "$expected" "$tmp/out"; then
        echo "no output line matches: $expected" >&2
        cat "$tmp/out" >&2
        exit 1
    fi
done
if test "$status" != 0; then
    echo "repl exited with $status" >&2
    cat "$tmp/out" >&2
    exit 1
fi
