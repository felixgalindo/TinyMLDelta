#!/usr/bin/env bash
# Measure the code size of the TinyMLDelta core for Cortex-M4, per feature
# configuration, and print a Markdown table.
#
#   tests/size/measure_size.sh
#   CROSS_CC=/path/to/arm-none-eabi-gcc tests/size/measure_size.sh
#
# Every configuration is also built with the strict warning set from
# tests/c/common.sh and -Werror, so this doubles as a cross-compile check.
# Sizes are per section of tinymldelta_core.o, not of a linked image; a port,
# libc and the application come on top. Code is .text; read-only data
# (.rodata*, mostly log format strings) is listed separately, since the
# "text" column of plain `size` adds the two together.
#
# License: Apache-2.0
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../.." && pwd)"
# shellcheck source=../c/common.sh
. "$ROOT/tests/c/common.sh"

CROSS_CC="${CROSS_CC:-arm-none-eabi-gcc}"
CROSS_SIZE="${CROSS_SIZE:-${CROSS_CC%gcc}size}"
TARGET_CFLAGS="-mcpu=cortex-m4 -mthumb -Os -std=c99"

if ! command -v "$CROSS_CC" >/dev/null 2>&1; then
  echo "error: $CROSS_CC not found (install the Arm GNU toolchain or set CROSS_CC)" >&2
  exit 2
fi

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

# name|defines
CONFIGS="defaults (logging off)|
COPY/ADD only, for NOR flash|-DTMD_FEAT_COPYADD=1 -DTMD_FEAT_LEGACY_CHUNKS=0
COPY/ADD only with LZ4, for NOR flash|-DTMD_FEAT_COPYADD=1 -DTMD_FEAT_LEGACY_CHUNKS=0 -DTMD_FEAT_LZ4TINY=1
LZ4 + COPY/ADD|-DTMD_FEAT_LZ4TINY=1 -DTMD_FEAT_COPYADD=1
logging on|-DTMD_FEAT_LOG=1"

echo "Compiler: $("$CROSS_CC" --version | head -1)"
echo "Flags: $TARGET_CFLAGS"
echo
echo "| Configuration | Code (.text) | Read-only data (.rodata) | .data | .bss | Defines |"
echo "|---------------|-------------:|-------------------------:|------:|-----:|---------|"
while IFS='|' read -r name defines; do
  # The flag variables hold several words each.
  # shellcheck disable=SC2086
  "$CROSS_CC" $TARGET_CFLAGS $TMD_WARN_CFLAGS $defines -I "$ROOT/runtime/include" \
    -c "$ROOT/runtime/src/tinymldelta_core.c" -o "$WORK/core.o"
  # Sum each kind of section from `size -A`, which lists them one per line.
  read -r text rodata data bss < <("$CROSS_SIZE" -A "$WORK/core.o" | awk '
    $1 ~ /^\.text/   { t += $2 }
    $1 ~ /^\.rodata/ { r += $2 }
    $1 ~ /^\.data/   { d += $2 }
    $1 ~ /^\.bss/    { b += $2 }
    END { print t + 0, r + 0, d + 0, b + 0 }')
  printf '| %s | %s | %s | %s | %s | `%s` |\n' \
    "$name" "$text" "$rodata" "$data" "$bss" "${defines:-(none)}"
done <<EOF
$CONFIGS
EOF
