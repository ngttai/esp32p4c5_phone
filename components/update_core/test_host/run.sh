#!/bin/sh
# Host-side tests for update_core (no IDF needed). Usage: run.sh
# NOTE: the image test reads <repo>/build/phone.bin, so run `idf.py build` first.
set -e
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../../.." && pwd)"
CJ="$ROOT/managed_components/espressif__cjson/cJSON"
OUT="${TMPDIR:-/tmp}/test_update_core"
"${HOST_CC:-/usr/bin/gcc}" -B/usr/bin -std=gnu11 -Wall -Wextra -g -fsanitize=address,undefined \
    -I"$HERE/../include" -I"$CJ" \
    -DPHONE_BIN_PATH="\"$ROOT/build/phone.bin\"" \
    "$HERE/test_update_core.c" "$HERE/../update_core.c" "$CJ/cJSON.c" -lm -o "$OUT"
"$OUT"
