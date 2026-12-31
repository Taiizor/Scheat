#!/bin/sh
# End-to-end test of the command line tool. usage: cli_test.sh path/to/scheat
# WINDOWS=1 skips what only exists on Unix (file modes, symbolic links)
set -eu
SCHEAT=$1
EXTRA=$(cd "$(dirname "$0")/../../testdata/extra" && pwd)
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
cd "$T"
fail() { echo "FAILED: $1"; exit 1; }
refuses() { if "$@" 2>/dev/null; then fail "should have failed: $*"; fi; }

mkdir -p "in/sub dir/ünïcode ığş" in/empty
long=$(printf 'n%.0s' $(seq 1 150))
seq 1 20000 > in/numbers.txt
head -c 50000 /dev/urandom > "in/sub dir/ünïcode ığş/random.bin"
: > in/zero
echo long > "in/$long.txt"
echo script > in/run.sh
chmod 755 in/run.sh
touch -d '2020-01-02 03:04:05' in/numbers.txt 2>/dev/null || touch -t 202001020304.05 in/numbers.txt
ln -s numbers.txt in/link

"$SCHEAT" compress -q in
[ -d in ] || fail "input was removed"
"$SCHEAT" test -q in.scheat
"$SCHEAT" list in.scheat | grep -q "ünïcode ığş/random.bin" || fail "list"
mkdir out
"$SCHEAT" decompress -q -C out in.scheat
diff -r in out/in || fail "directory round trip"
[ -n "${WINDOWS:-}" ] || [ -x out/in/run.sh ] || fail "mode lost"
[ -n "${WINDOWS:-}" ] || [ -L out/in/link ] || fail "link lost"
[ -z "$(find out/in/numbers.txt -newer in/run.sh)" ] || fail "time lost"
refuses "$SCHEAT" decompress -q -C out in.scheat
"$SCHEAT" decompress -q -f -C out in.scheat

for l in 0 1 2 3 4 5 6 7 8 9; do
    "$SCHEAT" c "-$l" < in/numbers.txt 2>/dev/null | "$SCHEAT" d > piped 2>/dev/null
    cmp piped in/numbers.txt || fail "pipe, level $l"
done
"$SCHEAT" c -q --no-verify -3 in/numbers.txt -o one.scheat
"$SCHEAT" c -q --verify -6 -f in/numbers.txt -o one6.scheat
refuses "$SCHEAT" c -q in/numbers.txt -o one.scheat
refuses "$SCHEAT" list one.scheat
"$SCHEAT" info one.scheat | grep -q "level 3" || fail "info"
"$SCHEAT" d -q one.scheat
cmp one in/numbers.txt || fail "file round trip"
"$SCHEAT" c -q --frame-size 64K -1 in/numbers.txt -o frames.scheat
"$SCHEAT" d -q -c frames.scheat | cmp - in/numbers.txt || fail "several frames"

head -c 2000 in.scheat > cut.scheat
refuses "$SCHEAT" test -q cut.scheat
refuses "$SCHEAT" test -q in/numbers.txt
refuses "$SCHEAT" d -q missing.scheat
refuses "$SCHEAT" d -q --memory 1K -c in.scheat
refuses "$SCHEAT" nonsense
refuses "$SCHEAT" c --unknown x
# names and links that point outside: skipped and reported, the rest is extracted
mkdir -p cage/dst
refuses "$SCHEAT" d -q -C cage/dst "$EXTRA/evil_paths.scheat"
[ "$(cat cage/dst/good.txt cage/dst/last.txt | tr '\n' ' ')" = "good last " ] || fail "good files next to bad ones"
[ "$(ls cage)" = dst ] || fail "wrote outside the destination"
for f in /tmp/scheat-outside*; do [ ! -e "$f" ] || fail "followed a hostile name: $f"; done
for f in cage/dst/up cage/dst/abs; do [ ! -L "$f" ] || fail "made a hostile link: $f"; done

for f in *.part*; do [ ! -e "$f" ] || fail "temporary file left behind: $f"; done
echo "command line: ok"
