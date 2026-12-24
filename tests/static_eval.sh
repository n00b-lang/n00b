#!/bin/sh
set -eu
N00B=$1
SRC=$2
TMP=${TMPDIR:-/tmp}/n00b-static-eval.$$
mkdir -p "$TMP"
trap 'rm -rf "$TMP"' EXIT HUP INT TERM
N00B_PATH="$SRC/tests/programs/static_eval${N00B_PATH:+:$N00B_PATH}" \
N00B_CACHE="$TMP/cache" "$N00B" build --dump-ir \
    "$SRC/tests/programs/static_eval/static_litmod.n" -o "$TMP/program" \
    > "$TMP/program.ir"
if grep -Eq 'comptime\.|@n00b_comptime|__n00bb_const_init' \
        "$TMP/program.ir"; then
    echo 'static evaluation left phase edges or static requests in runtime IR' >&2
    exit 1
fi
"$TMP/program" > "$TMP/out" 2>&1
grep -q '^STATIC_EVAL_PASS$' "$TMP/out"

cat >"$TMP/external.n" <<'EOF'
import sys.clock
const now: u64 = sys.clock.now_ns()
EOF
if N00B_DIAGNOSTIC_CODES=1 N00B_CACHE="$TMP/cache" \
        "$N00B" check "$TMP/external.n" >"$TMP/external.log" 2>&1; then
    echo 'static evaluation accepted an external clock read' >&2
    exit 1
fi
grep -q 'N00B-S0103' "$TMP/external.log"
if grep -q 'internal compiler error' "$TMP/external.log"; then
    cat "$TMP/external.log" >&2
    exit 1
fi
