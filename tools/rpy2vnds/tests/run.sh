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
diff -u "$here/expected.txt" "$tmp/got.txt" || { echo "rpy2vnds test (rpyc + rpa): FAILED"; exit 1; }
echo "rpy2vnds test (rpyc + rpa): OK"

# source-only game (.rpy)
mkdir -p "$tmp/rpy/game"
cp "$here/rpygame/script.rpy" "$tmp/rpy/game/"
for f in room.png "eileen happy.png" "eileen sad.png"; do cp "$tmp/src/room.png" "$tmp/rpy/game/$f"; done
: > "$tmp/rpy/game/theme.ogg"
"$here/../rpy2vnds" "$tmp/rpy" "$tmp/rpyout" 2>/dev/null
HT_TEXT=1 "$here/../../hosttest/hosttest" run "$tmp/rpyout" 1000 1 2>/dev/null | sed -n 's/^TEXT\[\(.*\)\]$/\1/p' > "$tmp/got2.txt"
diff -u "$here/expected_rpy.txt" "$tmp/got2.txt" || { echo "rpy2vnds test (rpy): FAILED"; cat "$tmp/rpyout/renpy_import.txt"; exit 1; }
grep -q "^beep theme.ogg$" "$tmp/rpyout/script/script.scr" || { echo "rpy2vnds test (voice beep): FAILED"; exit 1; }
echo "rpy2vnds test (rpy): OK"
