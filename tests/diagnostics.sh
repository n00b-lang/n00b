#!/bin/sh
set -u

compiler=$1
src=$2
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM

cd "$src" || exit 1
native_root=$(pwd -W 2>/dev/null || pwd)
export N00B_DIAGNOSTICS=terse
job_limit=${N00B_DIAGNOSTIC_JOBS:-4}
job_count=0
mkdir -p "$tmp/raw" "$tmp/actual"

throttle() {
    job_count=$((job_count + 1))
    if [ "$job_count" -ge "$job_limit" ]; then
        wait
        job_count=0
    fi
}

key() {
    printf '%s' "$1" | tr / _
}

modules() {
    name=${1##*/}
    printf '%s' "tests/diagnostics/modules/${name%.n}"
}

run_cases() {
    program=$1
    binary="$tmp/$(key "$program").bin"
    "$compiler" build --output "$binary" "$program" >/dev/null \
        2>"$tmp/raw/$(key "${program%.n}")"
    for expected in "${program%.n}".*.expected; do
        [ -f "$expected" ] || continue
        stem=${expected%.expected}
        raw="$tmp/raw/$(key "$stem")"
        "$binary" "${stem##*.}" >/dev/null 2>"$raw"
        echo $? >"$raw.status"
    done
}

checked=
for program in tests/diagnostics/*/*.n; do
    raw="$tmp/raw/$(key "${program%.n}")"
    case "$program" in
    tests/diagnostics/runtime/*)
        run_cases "$program" &
        throttle ;;
    tests/diagnostics/build/*)
        "$compiler" build --output "$tmp/$(key "$program").bin" "$program" \
            >/dev/null 2>"$raw" &
        throttle ;;
    *)
        if [ -d "$(modules "$program")" ]; then
            N00B_PATH=$(modules "$program") "$compiler" check \
                "$program" >/dev/null 2>"$raw" &
            throttle
        else
            checked="$checked $program"
        fi ;;
    esac
done
for layout in tests/diagnostics/*/*.layout.expected; do
    [ -f "$layout" ] || continue
    stem=${layout%.expected}
    N00B_DIAGNOSTICS= N00B_DIAGNOSTIC_CODES=false NO_COLOR=1 "$compiler" check \
        "${stem%.layout}.n" >/dev/null 2>"$tmp/raw/$(key "$stem")" &
    throttle
done
for package in tests/diagnostics/packages/*/; do
    package=${package%/}
    N00B_PATH=tests/diagnostics/packages "$compiler" check \
        "${package##*/}.facade" >/dev/null 2>"$tmp/raw/$(key "$package")" &
    throttle
done
"$compiler" check $checked >"$tmp/stdout" 2>"$tmp/check"
checked_status=$?
awk -v dir="$tmp/raw" '
    /^[^ ]/ {
        split($0, part, ":")
        name = part[1]
        sub(/\.n$/, "", name)
        gsub("/", "_", name)
    }
    name != "" { print > (dir "/" name) }
' "$tmp/check"
wait

failed=0
count=0
again=tests/diagnostics/lower/locked_writes
"$compiler" check "$again.n" >/dev/null 2>"$tmp/again"
if ! diff -u "$tmp/raw/$(key "$again")" "$tmp/again" >&2; then
    echo "checking $again.n again over its record warned differently" >&2
    failed=$((failed + 1))
fi
if [ "$checked_status" != 1 ]; then
    echo "n00b check exited $checked_status over the corpus, expected 1" >&2
    failed=$((failed + 1))
fi
for program in tests/diagnostics/*/*.n; do
    [ -f "${program%.n}.expected" ] && continue
    echo "missing ${program%.n}.expected" >&2
    failed=$((failed + 1))
done
for expected in tests/diagnostics/*/*.expected; do
    stem=${expected%.expected}
    raw="$tmp/raw/$(key "$stem")"
    actual="$tmp/actual/$(key "$stem")"
    [ -f "$raw" ] || : >"$raw"
    awk -v root="$PWD/" -v native="$native_root/" '{
        while ((at = index($0, root)) > 0)
            $0 = substr($0, 1, at - 1) substr($0, at + length(root))
        while ((at = index($0, native)) > 0)
            $0 = substr($0, 1, at - 1) substr($0, at + length(native))
        print
    }' "$raw" >"$actual"
    count=$((count + 1))
    if [ "${N00B_UPDATE_GOLDENS:-0}" = 1 ]; then
        cp "$actual" "$expected"
        continue
    fi
    if ! diff -u "$expected" "$actual" >"$tmp/diff"; then
        echo "mismatch: $stem" >&2
        cat "$tmp/diff" >&2
        failed=$((failed + 1))
        continue
    fi
    if [ -f "$raw.status" ] && [ "$(cat "$raw.status")" != 101 ]; then
        echo "exit status $(cat "$raw.status"), expected 101: $stem" >&2
        failed=$((failed + 1))
    fi
done
echo "$count diagnostic goldens checked, $failed failed"
[ "$failed" -eq 0 ]
