#!/usr/bin/env bash
# Measure the code size of the TinyMLDelta core for Cortex-M4, per feature
# configuration, and print a Markdown table.
#
#   tests/size/measure_size.sh
#   CROSS_CC=/path/to/arm-none-eabi-gcc tests/size/measure_size.sh
#
# Every configuration is also built with the strict warning set from
# tests/c/common.sh and -Werror, so this doubles as a cross-compile check.
# Sizes are the .text, .data and .bss of tinymldelta_core.o, not of a linked
# image; a port, libc and the application come on top.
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
CONFIGS="minimal (logging off)|-DTMD_FEAT_LOG=0
LZ4 + COPY/ADD (logging off)|-DTMD_FEAT_LOG=0 -DTMD_FEAT_LZ4TINY=1 -DTMD_FEAT_COPYADD=1
current defaults (logging on)|"

echo "Compiler: $("$CROSS_CC" --version | head -1)"
echo "Flags: $TARGET_CFLAGS"
echo
echo "| Configuration | .text | .data | .bss | Defines |"
echo "|---------------|------:|------:|-----:|---------|"
while IFS='|' read -r name defines; do
  # The flag variables hold several words each.
  # shellcheck disable=SC2086
  "$CROSS_CC" $TARGET_CFLAGS $TMD_WARN_CFLAGS $defines -I "$ROOT/runtime/include" \
    -c "$ROOT/runtime/src/tinymldelta_core.c" -o "$WORK/core.o"
  read -r text data bss _ < <("$CROSS_SIZE" "$WORK/core.o" | tail -1)
  printf '| %s | %s | %s | %s | `%s` |\n' "$name" "$text" "$data" "$bss" "${defines:-(none)}"
done <<EOF
$CONFIGS
EOF
