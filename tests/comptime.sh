#!/bin/sh
set -u

compiler=$1
programs=$2
group=$3
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM
failed=0

builds() {
    name=$1
    shift
    if ! "$compiler" build --output "$tmp/$name" "$@" \
        >"$tmp/$name.out" 2>"$tmp/$name.err"; then
        echo "$name: build failed" >&2
        cat "$tmp/$name.out" "$tmp/$name.err" >&2
        failed=1
        return 1
    fi
}

prints() {
    name=$1
    expected=$2
    shift 2
    builds "$name" "$@" || return
    "$tmp/$name" >/dev/null 2>"$tmp/$name.run"
    if [ "$(cat "$tmp/$name.run")" != "$expected" ]; then
        echo "$name: expected '$expected', got '$(cat "$tmp/$name.run")'" >&2
        failed=1
    fi
}

rejects() {
    name=$1
    code=$2
    shift 2
    if N00B_DIAGNOSTICS=terse "$compiler" build \
        --output "$tmp/$name" "$@" >"$tmp/$name.out" 2>"$tmp/$name.err"; then
        echo "$name: build succeeded but should report $code" >&2
        failed=1
    elif ! grep -q "$code" "$tmp/$name.err"; then
        echo "$name: expected $code" >&2
        cat "$tmp/$name.err" >&2
        failed=1
    fi
}

warns() {
    name=$1
    code=$2
    shift 2
    prints "$name" "$@" || return
    if ! grep -q "$code" "$tmp/$name.err"; then
        echo "$name: expected warning $code" >&2
        cat "$tmp/$name.err" >&2
        failed=1
    fi
}

prunes() {
    name=$1
    expected=$2
    pruned=$3
    shift 3
    if ! N00BB_PROFILE_COMPILE=1 "$compiler" build --output "$tmp/$name" \
        "$@" >"$tmp/$name.out" 2>"$tmp/$name.err"; then
        echo "$name: build failed" >&2
        cat "$tmp/$name.out" "$tmp/$name.err" >&2
        failed=1
        return
    fi
    want=$(for each in $pruned; do echo "PROFILE comptime-pruned $each"; done)
    if [ "$(grep comptime-pruned "$tmp/$name.err")" != "$want" ]; then
        echo "$name: expected only $pruned pruned" >&2
        grep comptime-pruned "$tmp/$name.err" >&2
        failed=1
    fi
    "$tmp/$name" >/dev/null 2>"$tmp/$name.run"
    if [ "$(cat "$tmp/$name.run")" != "$expected" ]; then
        echo "$name: expected '$expected', got '$(cat "$tmp/$name.run")'" >&2
        failed=1
    fi
}

case $group in
imports)
    N00B_PATH="$programs/imports" warns changer N00B-B0114 \
        "imported state kept" "$programs/imports/changer.n"
    N00B_PATH="$programs/imports" prints starter "comptime_main change kept" \
        "$programs/imports/starter.n"
    N00B_PATH="$programs/identity" prints identity \
        "same object across modules" "$programs/identity/user.n" ;;
values)
    prints baked "baked" "$programs/baked.n"
    prints templates "templated
floats" "$programs/templates.n"
    prints const_once "const baked, not recomputed" "$programs/const_once.n"
    prints const_unpack_once "unpacked const baked, not recomputed" \
        "$programs/const_unpack_once.n"
    prints heap_values \
        "hello from comptime, long enough to live on the heap" \
        "$programs/heap_values.n" ;;
graphs)
    prints record_list "second entry with a heap name
mutable at runtime" "$programs/record_list.n"
    N00BB_PROFILE_COMPILE=1 N00B_PATH="$programs/imported" prints imported "five" \
        "$programs/imported/app.n"
    emissions=$(grep -c '^PROFILE llvm-compile .* app functions=' "$tmp/imported.err" || true)
    if [ "$emissions" -gt 1 ]; then
        echo "imported: runtime-only root generated $emissions times instead of at most once" >&2
        failed=1
    fi ;;
start)
    if N00B_CACHE_LOG="$tmp/comptime_main.cache" N00B_PATH="$programs" builds comptime_main "$programs/comptime_main.n"; then
        if ! "$tmp/comptime_main" >"$tmp/comptime_main.run.out" 2>"$tmp/comptime_main.run.err"; then
            cat "$tmp/comptime_main.run.err" >&2
            failed=1
        fi
        if ! python3 - "$tmp" <<'OUTPUT_POLICY'
from pathlib import Path
import sys
root = Path(sys.argv[1])
expected = {
    'out': ['policy:stdout', 'policy:argument', 'policy:bytes'],
    'err': ['policy:stderr', 'policy:argument', 'policy:bytes', 'policy:failure',
            'policy:else', 'policy:and', 'policy:callback', 'policy:constant', 'policy:entry'],
    'run.out': ['policy:argument', 'policy:bytes'],
    'run.err': ['policy:argument', 'policy:bytes', 'policy:after explicit',
                'policy:shared or', 'comptime_main ran'],
}
cache = root / 'comptime_main.cache'
imported_cached = cache.exists() and 'program reuse scc output_policy' in cache.read_text().splitlines()
if imported_cached:
    expected['out'] = []
    expected['err'] = ['policy:entry']
for suffix, wanted in expected.items():
    lines = (root / ('comptime_main.' + suffix)).read_text().splitlines()
    actual = [line for line in lines if line.startswith('policy:')] if suffix in ('out', 'err') else lines
    if actual != wanted:
        raise SystemExit(f'comptime output policy {suffix}: expected {wanted!r}, got {actual!r}')
OUTPUT_POLICY
        then failed=1; fi
    fi
    prunes runtime_prune "bumped from comptime
phase recomputed
items from comptime
kept" "runtime_prune.bumped runtime_prune.items runtime_prune.kept runtime_prune.callback_saved" \
        --no-specialize "$programs/runtime_prune.n"
    prunes prune_literal "list kept" prune_literal.names \
        "$programs/prune_literal.n" ;;
entry)
    prints entry_exit "frozen at exit" "$programs/entry_exit.n"
    prints runtime_branch "comptime" "$programs/runtime_branch.n"
    prints loop_back "loop-back ok" "$programs/loop_back.n"
    sh "$(dirname "$programs")/../debug_channels.sh" "$compiler" "$(dirname "$programs")/debug" format || failed=1 ;;
failures)
    rejects entry_failure N00B-B0110 "$programs/entry_failure.n"
    N00B_PATH="$programs/module_exit" rejects module_exit N00B-B0112 \
        "$programs/module_exit/app.n"
    rejects timeout N00B-B0111 --comptime-timeout 1 "$programs/timeout.n"
    sh "$(dirname "$programs")/../debug_channels.sh" "$compiler" "$(dirname "$programs")/debug" channels || failed=1 ;;
*)
    echo "unknown group '$group'" >&2
    failed=1 ;;
esac
exit $failed
