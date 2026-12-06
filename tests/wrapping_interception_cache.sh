#!/bin/sh
set -eu

compiler=$1
src=$2
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM
export N00B_CACHE="${3:-$tmp/cache}"
export N00B_DIAGNOSTICS=terse
export N00B_DIAGNOSTIC_CODES=true
mkdir -p "$tmp/modules"
cp "$src/tests/programs/wrapping/modules/interception_"*.n "$tmp/modules/"
cd "$tmp/modules"

build() {
    program=$1
    stage=$2
    if ! N00B_CACHE_LOG="$tmp/$stage.cache" "$compiler" build --explain-wrappers --output "$tmp/$stage" "$program.n" >"$tmp/$stage.explain" 2>"$tmp/$stage.err"; then
        cat "$tmp/$stage.err" >&2
        exit 1
    fi
    if ! "$tmp/$stage"; then
        echo "runtime failure: $stage" >&2
        exit 1
    fi
}

cache_event() {
    if ! grep -F "$2 scc interception_provider" "$tmp/$1.cache" >/dev/null; then
        echo "missing cache event: $2 interception_provider in $1" >&2
        cat "$tmp/$1.cache" >&2
        exit 1
    fi
}

build interception_warmup warmup
cache_event warmup store
build interception_consumer base-first
build interception_consumer base-warm
cache_event base-warm reuse
diff -u "$tmp/base-first.explain" "$tmp/base-warm.explain"
grep -F 'required clause 1: matched' "$tmp/base-first.explain" >/dev/null
grep -F 'excluded: predicate is false' "$tmp/base-first.explain" >/dev/null

python3 - <<'CHANGE'
from pathlib import Path
provider = Path('interception_provider.n')
consumer = Path('interception_consumer.n')
provider.write_text(provider.read_text().replace('return next() + calls', 'return next() + calls + 10'))
consumer.write_text(consumer.read_text().replace('get() == 42', 'get() == 52'))
CHANGE
build interception_consumer body-first
cache_event body-first store
build interception_consumer body-warm
cache_event body-warm reuse
diff -u "$tmp/body-first.explain" "$tmp/body-warm.explain"

python3 - <<'CHANGE'
from pathlib import Path
provider = Path('interception_provider.n')
consumer = Path('interception_consumer.n')
provider.write_text(provider.read_text().replace('calls += 1', 'calls += 1; events += 1'))
consumer.write_text(consumer.read_text().replace('global_changes == 0', 'global_changes == 1').replace('events == 0', 'events == 1'))
CHANGE
build interception_consumer effects-first
cache_event effects-first store
build interception_consumer effects-warm
cache_event effects-warm reuse
diff -u "$tmp/effects-first.explain" "$tmp/effects-warm.explain"
grep -F 'required clause 1: matched' "$tmp/effects-first.explain" >/dev/null
grep -F 'clause 1: selected; where may_effect' "$tmp/effects-first.explain" >/dev/null
if [ -n "${4:-}" ]; then
    mkdir -p "$tmp/clean-cache"
    cp -R "$4/." "$tmp/clean-cache/"
fi
N00B_CACHE="$tmp/clean-cache" build interception_consumer effects-clean
diff -u "$tmp/effects-first.explain" "$tmp/effects-clean.explain"

python3 - <<'CHANGE'
from pathlib import Path
provider = Path('interception_provider.n')
provider.write_text(provider.read_text().replace('-> uint where', '-> string where'))
CHANGE
for stage in filter-first filter-warm; do
    if "$compiler" check interception_consumer.n >"$tmp/$stage.out" 2>"$tmp/$stage.err"; then
        echo "cached signature exclusion was accepted: $stage" >&2
        exit 1
    fi
    if ! grep -F 'required wrapper clause 1 has no reachable matching operation' "$tmp/$stage.err" >/dev/null; then
        cat "$tmp/$stage.err" >&2
        exit 1
    fi
    if grep -F 'internal compiler error' "$tmp/$stage.err" >/dev/null; then
        cat "$tmp/$stage.err" >&2
        exit 1
    fi
done
