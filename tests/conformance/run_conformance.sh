#!/usr/bin/env bash
# Run the port-conformance check (tmd_conformance.c) where it can run on a
# host: on the NOR-flash test port at write blocks 1, 8 and 16, on lenient
# flash and without the optional CRC-32 hook, and on the POSIX example port,
# where the flip is also checked across restarts. Then give the NOR port one
# defect at a time and expect the check that covers it to fail.
#
# Honors CC, CXX, CFLAGS, CXXFLAGS and the warning flags (see common.sh), PY
# (for the POSIX flash image) and RUNNER, which wraps the binaries.
# License: Apache-2.0
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../.." && pwd)"
# shellcheck source=../c/common.sh
. "$ROOT/tests/c/common.sh"
PY="${PY:-python3}"

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

INC="-I$ROOT/runtime/include -I$ROOT/tests/c/ports -I$HERE"
echo "[build] conformance check + core on the NOR-flash test port and on the POSIX port"
# shellcheck disable=SC2086  # flag lists are intentionally word-split
$CC $CFLAGS $TMD_STD_CFLAGS $TMD_WARN_CFLAGS $INC -c "$ROOT/runtime/src/tinymldelta_core.c" \
  -o "$WORK/core.o"
# shellcheck disable=SC2086
$CC $CFLAGS $TMD_STD_CFLAGS $TMD_WARN_CFLAGS $INC -c "$HERE/tmd_conformance.c" \
  -o "$WORK/conformance.o"
# shellcheck disable=SC2086
$CXX $CXXFLAGS $TMD_STD_CXXFLAGS $TMD_WARN_CXXFLAGS $INC -c "$HERE/nor_main.cpp" \
  -o "$WORK/nor_main.o"
# shellcheck disable=SC2086
$CXX $CXXFLAGS "$WORK/core.o" "$WORK/conformance.o" "$WORK/nor_main.o" -o "$WORK/conformance_nor"
# The POSIX port is example code with its own flags (its Makefile's -std=c11);
# the check and the core keep the strict set.
# shellcheck disable=SC2086
$CC $CFLAGS -std=c11 -Wall -Wextra -Werror $INC -I"$ROOT/examples/posix" \
  -c "$ROOT/examples/posix/tinymldelta_ports_posix.c" -o "$WORK/posix_port.o"
# shellcheck disable=SC2086
$CC $CFLAGS $TMD_STD_CFLAGS $TMD_WARN_CFLAGS $INC -c "$HERE/posix_main.c" -o "$WORK/posix_main.o"
# shellcheck disable=SC2086
$CC $CFLAGS "$WORK/core.o" "$WORK/conformance.o" "$WORK/posix_port.o" "$WORK/posix_main.o" \
  -o "$WORK/conformance_posix"

pass=0
fail=0
result() {  # result <label> <ok 0|1> <log>
  if [ "$2" = 0 ]; then
    echo "  [PASS] $1"
    pass=$((pass + 1))
  else
    echo "  [FAIL] $1"
    sed 's/^/         /' "$3" | tail -n 12
    fail=$((fail + 1))
  fi
}
# conforms <label> <checks> <command...>: all <checks> checks run and pass.
conforms() {
  local label=$1 checks=$2
  shift 2
  local ok=0
  ${RUNNER:-} "$@" >"$WORK/out.log" 2>&1 || ok=1
  grep -qx "conformance: all $checks checks passed" "$WORK/out.log" || ok=1
  result "$label: $(tail -n 1 "$WORK/out.log")" "$ok" "$WORK/out.log"
}
# persist <stage> <expect 0|1> <label>: one stage of the flip-persistence
# check on the POSIX port, each stage its own process, as after a reset.
persist() {
  local ok=0 got=0
  ${RUNNER:-} "$WORK/conformance_posix" --persist "$1" "$WORK/flash.bin" \
    "$WORK/active_slot.txt" >"$WORK/out.log" 2>&1 || got=1
  [ "$got" = "$2" ] || ok=1
  if [ "$2" = 0 ]; then
    grep -q "^PASS persist $1" "$WORK/out.log" || ok=1
  else
    grep -q "^FAIL persist $1:" "$WORK/out.log" || ok=1
  fi
  result "$3: $(tail -n 1 "$WORK/out.log")" "$ok" "$WORK/out.log"
}
# catches <defect> <check>: the check that covers the defect fails.
catches() {
  local ok=0
  if ${RUNNER:-} "$WORK/conformance_nor" --write-block 8 --defect "$1" >"$WORK/out.log" 2>&1; then
    ok=1
  fi
  grep -q "^FAIL $2:" "$WORK/out.log" || ok=1
  result "defect $1 fails the $2 check" "$ok" "$WORK/out.log"
}

echo "[conforming ports]"
for wb in 1 8 16; do
  conforms "NOR port, write block $wb" 8 "$WORK/conformance_nor" --write-block "$wb"
done
conforms "NOR port, lenient" 8 "$WORK/conformance_nor" --lenient
# crc32 is optional: without it the check is skipped, not failed, and the
# others still run.
conforms "NOR port, no crc32 hook" 7 "$WORK/conformance_nor" --no-crc32
grep -qx "SKIP crc32: not set (optional)" "$WORK/out.log" ||
  result "the crc32 check says it was skipped" 1 "$WORK/out.log"
"$PY" "$ROOT/examples/posix/make_flash.py" --flash "$WORK/flash.bin" \
  --base "$ROOT/examples/posix/base.tflite" >/dev/null
conforms "POSIX example port" 8 "$WORK/conformance_posix" "$WORK/flash.bin" "$WORK/active_slot.txt"

echo "[flip across restarts, POSIX port]"
persist 1 0 "stage 1 sets slot 1"
persist 2 0 "stage 2, a new process, finds slot 1 and sets slot 0"
persist 3 0 "stage 3, a new process, finds slot 0"
persist 1 0 "stage 1 again"
rm -f "$WORK/active_slot.txt" # the marker lost, as if the flip never reached flash
persist 2 1 "a lost marker fails stage 2"

echo "[defects found]"
catches erase-noop erase
catches write-short program
catches read-offset erase
catches crc-wrong crc32
catches active-bad active
catches flip-noop flip
catches slots-differ layout
catches block-odd layout

echo
echo "$pass passed, $fail failed"
if [ "$fail" -eq 0 ]; then echo "OK"; else echo "FAIL"; fi
[ "$fail" -eq 0 ]
