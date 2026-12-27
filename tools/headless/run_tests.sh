#!/bin/sh
# Runs the headless harness scenarios and compares against the reference
# hashes recorded from the original (pre-port) code on a little-endian host.
#
# Usage: tools/headless/run_tests.sh <path-to-headless-binary> [--update]
#
# Reference files (tools/headless/ref/):
#   <name>.sha256  sha256 of the complete per-frame hash output
#   <name>.txt     every 4th frame's hash line, to locate the first divergence
set -e
BIN=${1:?usage: run_tests.sh <headless-binary> [--update]}
UPDATE=$2
DIR=$(cd "$(dirname "$0")" && pwd)
REF=$DIR/ref
ASSETS=${ASSETS:-zelda3_assets.dat}
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
mkdir -p "$REF"
fail=0

run() {
  name=$1; shift
  "$BIN" --assets "$ASSETS" "$@" > "$TMP/$name.out" 2> "$TMP/$name.err"
  sha=$(sha256sum < "$TMP/$name.out" | cut -d' ' -f1)
  awk '$1 % 4 == 0' "$TMP/$name.out" > "$TMP/$name.txt"
  if [ "$UPDATE" = "--update" ]; then
    echo "$sha" > "$REF/$name.sha256"
    cp "$TMP/$name.txt" "$REF/$name.txt"
    echo "UPDATED $name"
  elif [ "$sha" = "$(cat "$REF/$name.sha256")" ]; then
    echo "PASS $name ($(wc -l < "$TMP/$name.out") frames)"
  else
    echo "FAIL $name; first differing sampled frame:"
    diff "$REF/$name.txt" "$TMP/$name.txt" | head -4 || true
    fail=1
  fi
}

# Boot, intro, title, attract mode (poly renderer, mode 7 story), no input.
run attract --frames 6000
# File select -> Dark World gameplay: walking, sword, items, map, menu, text.
run gameplay --sram "$DIR/sram_ch7.bin" --input "$DIR/test_input.txt" --frames 3600

exit $fail
