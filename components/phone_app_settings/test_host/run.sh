#!/bin/sh
# Host-side tests of the pure helpers in phone_app_settings (no IDF needed). Usage: run.sh
set -e
HERE="$(cd "$(dirname "$0")" && pwd)"
CC="${HOST_CC:-/usr/bin/gcc}"
FLAGS="-B/usr/bin -std=gnu11 -Wall -Wextra -Werror -g -fsanitize=address,undefined -I$HERE/.."
T="${TMPDIR:-/tmp}"
$CC $FLAGS "$HERE/test_clock_fmt.c" "$HERE/../phone_clock_fmt.c" -o "$T/test_clock_fmt"
"$T/test_clock_fmt"
$CC $FLAGS "$HERE/test_wall_fmt.c" "$HERE/../phone_wall_fmt.c" -o "$T/test_wall_fmt"
"$T/test_wall_fmt"
