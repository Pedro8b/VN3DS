#!/bin/sh
# Converts a synthetic Ren'Py game (packed in an RPA-3.0 archive) and plays it headless
# with tools/hosttest, checking the dialogue order. Needs python3, g++, zlib, and the
# hosttest dependencies (libvorbisidec, lua5.1).
set -e
here=$(cd "$(dirname "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
make -s -C "$here/.." >/dev/null
make -s -C "$here/../../hosttest" >/dev/null
python3 -I "$here/make_synthetic.py" "$tmp/src"
mkdir -p "$tmp/game/game"
python3 -I "$here/make_rpa.py" "$tmp/game/game/archive.rpa" "$tmp/src"
"$here/../rpy2vnds" "$tmp/game" "$tmp/out" 2>/dev/null
HT_TEXT=1 "$here/../../hosttest/hosttest" run "$tmp/out" 1000 1 2>/dev/null | sed -n 's/^TEXT\[\(.*\)\]$/\1/p' > "$tmp/got.txt"
if diff -u "$here/expected.txt" "$tmp/got.txt"; then echo "rpy2vnds test: OK"; else echo "rpy2vnds test: FAILED"; exit 1; fi
