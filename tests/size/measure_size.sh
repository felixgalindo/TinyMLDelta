#!/usr/bin/env bash
# Measure the code size of the TinyMLDelta core for Cortex-M4, per feature
# configuration, and print a Markdown table.
#
#   tests/size/measure_size.sh
#   tests/size/measure_size.sh --check     # also fail if over budget
#   CROSS_CC=/path/to/arm-none-eabi-gcc tests/size/measure_size.sh
#
# The budget file (tests/size/budget.txt, or BUDGET_FILE) gives each
# configuration's largest allowed code (.text) size. With --check the script
# exits 1 when a configuration is over its budget or has none, or when the file
# names a configuration the script does not build.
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

CHECK=0
case "${1:-}" in
  "") ;;
  --check) CHECK=1 ;;
  *) echo "usage: $0 [--check]" >&2; exit 2 ;;
esac
BUDGET_FILE="${BUDGET_FILE:-$HERE/budget.txt}"
if [ "$CHECK" = 1 ] && [ ! -f "$BUDGET_FILE" ]; then
  echo "error: no budget file $BUDGET_FILE" >&2
  exit 2
fi

CROSS_CC="${CROSS_CC:-arm-none-eabi-gcc}"
CROSS_SIZE="${CROSS_SIZE:-${CROSS_CC%gcc}size}"
TARGET_CFLAGS="-mcpu=cortex-m4 -mthumb -Os -std=c99"

if ! command -v "$CROSS_CC" >/dev/null 2>&1; then
  echo "error: $CROSS_CC not found (install the Arm GNU toolchain or set CROSS_CC)" >&2
  exit 2
fi
if ! command -v "$CROSS_SIZE" >/dev/null 2>&1; then
  echo "error: $CROSS_SIZE not found (set CROSS_SIZE to the toolchain's size tool)" >&2
  exit 2
fi

# With --check, every budget line must be one configuration and one whole
# number of bytes, and each configuration may appear once.
if [ "$CHECK" = 1 ]; then
  bad=0
  while read -r bid bval brest; do
    case "$bid" in "" | "#"*) continue ;; esac
    if [ -z "$bval" ] || [ -n "$brest" ]; then
      echo "measure_size: $BUDGET_FILE: '$bid' needs one budget, a whole number of bytes" >&2
      bad=1
    elif ! [[ "$bval" =~ ^[0-9]+$ ]]; then
      echo "measure_size: $BUDGET_FILE: '$bval' is not a whole number of bytes" >&2
      bad=1
    fi
  done <"$BUDGET_FILE"
  for dup in $(awk '$1 !~ /^#/ && NF { n[$1]++ } END { for (k in n) if (n[k] > 1) print k ":" n[k] }' "$BUDGET_FILE"); do
    echo "measure_size: $BUDGET_FILE: ${dup%%:*} has ${dup#*:} budgets" >&2
    bad=1
  done
  [ "$bad" = 0 ] || exit 2
fi

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

# id|name|defines (the id names the configuration in the budget file)
CONFIGS="defaults|defaults: COPY/ADD, RAW and RLE, CRC32, logging off|
lz4|defaults + LZ4|-DTMD_FEAT_LZ4TINY=1
legacy|COPY/ADD and positional chunks|-DTMD_FEAT_LEGACY_CHUNKS=1
posonly|positional chunks only|-DTMD_FEAT_COPYADD=0 -DTMD_FEAT_LEGACY_CHUNKS=1
log|logging on|-DTMD_FEAT_LOG=1"

# budget_for <id>: the budget for a configuration, or nothing.
budget_for() {
  [ -f "$BUDGET_FILE" ] || return 0
  awk -v id="$1" '$1 == id { print $2 }' "$BUDGET_FILE"
}
over=0

echo "Compiler: $("$CROSS_CC" --version | head -1)"
echo "Flags: $TARGET_CFLAGS"
echo
echo "| Id | Configuration | Code (.text) | Budget | Read-only data (.rodata) | .data | .bss | Defines |"
echo "|----|---------------|-------------:|-------:|-------------------------:|------:|-----:|---------|"
while IFS='|' read -r id name defines; do
  # The flag variables hold several words each.
  # shellcheck disable=SC2086
  "$CROSS_CC" $TARGET_CFLAGS $TMD_WARN_CFLAGS $defines -I "$ROOT/runtime/include" \
    -c "$ROOT/runtime/src/tinymldelta_core.c" -o "$WORK/core.o"
  # Sum each kind of section from `size -A`, which lists them one per line.
  # The tool runs in a plain command substitution, so set -e stops the script
  # if it fails; a size of 0 is an error too, never "within budget".
  sections="$("$CROSS_SIZE" -A "$WORK/core.o")"
  read -r text rodata data bss < <(printf '%s\n' "$sections" | awk '
    $1 ~ /^\.text/   { t += $2 }
    $1 ~ /^\.rodata/ { r += $2 }
    $1 ~ /^\.data/   { d += $2 }
    $1 ~ /^\.bss/    { b += $2 }
    END { print t + 0, r + 0, d + 0, b + 0 }')
  if [ "$text" -le 0 ]; then
    echo "measure_size: $CROSS_SIZE reported no .text for $id" >&2
    exit 2
  fi
  budget="$(budget_for "$id")"
  printf '| %s | %s | %s | %s | %s | %s | %s | `%s` |\n' "$id" "$name" "$text" \
    "${budget:-none}" "$rodata" "$data" "$bss" "${defines:-(none)}"
  if [ "$CHECK" = 1 ] && [ -z "$budget" ]; then
    echo "measure_size: $id has no budget in $BUDGET_FILE" >&2
    over=1
  elif [ "$CHECK" = 1 ] && [ "$text" -gt "$budget" ]; then
    echo "measure_size: $id is $text B, over its budget of $budget B" >&2
    over=1
  fi
done <<EOF
$CONFIGS
EOF

if [ "$CHECK" = 1 ]; then
  ids="$(echo "$CONFIGS" | cut -d'|' -f1)"
  for b in $(awk '$1 !~ /^#/ && NF { print $1 }' "$BUDGET_FILE"); do
    if ! echo "$ids" | grep -qx "$b"; then
      echo "measure_size: $BUDGET_FILE names $b, which this script does not build" >&2
      over=1
    fi
  done
  [ "$over" = 0 ] || exit 1
  echo
  echo "Every configuration is within its budget ($BUDGET_FILE)."
fi
