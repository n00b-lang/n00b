#!/bin/sh
set -u

compiler=$1
tmp=$(mktemp -d)
trap 'chmod -R u+rwx "$tmp" 2>/dev/null; rm -rf "$tmp"' EXIT HUP INT TERM

if [ "$(id -u)" = 0 ]; then
    exit 0
fi

mkdir -p "$tmp/pkg/locked"
printf 'func main() { }\n' >"$tmp/pkg/main.n"
printf 'func ignored() { }\n' >"$tmp/pkg/locked/hidden.n"
chmod 000 "$tmp/pkg/locked"

cd "$tmp/pkg" && "$compiler" build main.n -o "$tmp/program"
