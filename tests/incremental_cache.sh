#!/bin/sh
set -eu
compiler=$1
sources=$2
part=$3
mode=${4:-}
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM
export N00B_CACHE="${N00B_CACHE:-$tmp/cache}"
mkdir -p "$tmp/source" "$tmp/consumer"
cp "$sources/"*.n "$tmp/source/"
cd "$tmp/source"

build() {
    label=$1
    shift
    if ! N00B_CACHE_LOG="$tmp/$label.cache" "$compiler" build --output "$tmp/$label" "$@" >"$tmp/$label.log" 2>&1; then
        cat "$tmp/$label.log" >&2
        exit 1
    fi
    "$tmp/$label"
}

case "$part" in
source)
    cp "$sources/../wrapping/internal_callbacks.n" internal_callbacks.n
    cat > all.n <<'PROGRAM'
import wrap_consumer
import internal_callbacks
import generic_values
import generic_fields
import imported_traits
import imported_consts
import ping
require ping.ping(5) == 0
PROGRAM
    build first all.n
    build warm all.n
    grep -F 'reuse scc wrap_provider' "$tmp/warm.cache" >/dev/null
    grep -F 'reuse scc internal_callbacks' "$tmp/warm.cache" >/dev/null
    grep -F 'reuse scc ping,pong' "$tmp/warm.cache" >/dev/null
    if grep -q '^program store scc\|^program store instance ' "$tmp/warm.cache"; then
        cat "$tmp/warm.cache" >&2
        exit 1
    fi
    python3 - <<'CHANGE'
from pathlib import Path
p = Path('wrap_provider.n')
p.write_text(p.read_text().replace('calls += 1', 'calls += 2'))
p = Path('wrap_consumer.n')
p.write_text(p.read_text().replace('calls == 2', 'calls == 4'))
CHANGE
    build body all.n
    grep -F 'store scc wrap_provider' "$tmp/body.cache" >/dev/null
    python3 - <<'CHANGE'
from pathlib import Path
p = Path('wrap_provider.n')
p.write_text(p.read_text().replace('number: int = 2', 'number: int = 3'))
p = Path('wrap_consumer.n')
p.write_text(p.read_text().replace('number() == 2', 'number() == 3'))
CHANGE
    build interface all.n
    grep -F 'store scc wrap_provider' "$tmp/interface.cache" >/dev/null
    ;;
lto)
    if ! "$compiler" library --emit-interface "$tmp/provider.n00bi" --output "$tmp/provider.n00bm" wrap_provider.n >"$tmp/library.log" 2>&1; then
        cat "$tmp/library.log" >&2
        exit 1
    fi
    cp wrap_consumer.n "$tmp/consumer/main.n"
    rm -rf "$tmp/source"
    cd "$tmp/consumer"
    build frozen $mode --link-interface "$tmp/provider.n00bi" main.n
    cp "$sources/../features/trait_dispatch.n" trait_dispatch.n
    cat > other.n <<'OTHER'
import trait_dispatch
import wrap_provider
let item = wrap_provider.make(true)
require item.read() and item.echo(7) == 7
require item.calls == 2 and item.number() == 2
OTHER
    build boxed $mode --no-specialize --link-interface "$tmp/provider.n00bi" other.n
    ;;
*) echo "unknown cache scenario: $part" >&2; exit 1 ;;
esac
