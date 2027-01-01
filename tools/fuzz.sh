#!/bin/sh
# Runs both fuzzers in parallel. usage: tools/fuzz.sh BUILD_DIR SECONDS
# Findings are written to ./findings; the exit code tells whether there were any.
set -eu
BUILD=$1
SECONDS_EACH=$2
ROOT=$(cd "$(dirname "$0")/.." && pwd)
mkdir -p corpus/decompress corpus/roundtrip findings
find "$ROOT/testdata/vectors" -name '*.scheat' -size -20k -exec cp {} corpus/decompress/ \;
cp "$ROOT"/testdata/extra/copies.scheat "$ROOT"/testdata/extra/sorted*.scheat corpus/decompress/
for f in "$ROOT"/testdata/samples/*; do
    for level in 2 5 6; do # the first byte of an input selects the level
        { printf '%b' "\\0$level"; head -c 9000 "$f"; } > "corpus/roundtrip/$level-$(basename "$f")"
    done
done
{ printf '\005'; tail -c 9000 "$ROOT/testdata/samples/machine.bin"; } > corpus/roundtrip/machine-end
{ printf '\006'; tail -c 9000 "$ROOT/testdata/samples/opcodes.bin"; } > corpus/roundtrip/opcodes-end
{ printf '\006'; tail -c 30000 "$ROOT/testdata/samples/arm64.bin" | head -c 9000; } > corpus/roundtrip/arm64-end
common="-max_total_time=$SECONDS_EACH -rss_limit_mb=4000 -timeout=60 -print_final_stats=1"
status=0
# shellcheck disable=SC2086
"$BUILD/fuzz/fuzz_decompress" $common -max_len=20000 -artifact_prefix=findings/decompress- corpus/decompress > decompress.log 2>&1 &
pid=$!
# shellcheck disable=SC2086
"$BUILD/fuzz/fuzz_roundtrip" $common -max_len=10000 -artifact_prefix=findings/roundtrip- corpus/roundtrip > roundtrip.log 2>&1 || status=1
wait $pid || status=1
for log in decompress.log roundtrip.log; do
    echo "== $log"
    grep -E 'ERROR|SUMMARY|stat::number_of_executed_units|stat::peak_rss' "$log" || true
done
[ $status -eq 0 ] || { tail -40 decompress.log roundtrip.log; exit 1; }
