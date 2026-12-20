#!/usr/bin/env bash
# Self-test for the POSIX port (`make test`): build a file-backed flash image
# holding base.tflite, apply a patch to target.tflite and then the reverse
# patch, and after each check the active-slot marker, that no temporary marker
# file is left behind, and that the active slot holds the expected model.
#
# Runs in a temporary directory, so the tracked active_slot.txt is not touched.
# Honours PY and RUNNER (which wraps demo_apply, for example valgrind).
# License: Apache-2.0
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../.." && pwd)"
PY="${PY:-python3}"
SLOT_BYTES=131072  # TMD_POSIX_SLOT_BYTES in flash_layout.h

W="$(mktemp -d)"
trap 'rm -rf "$W"' EXIT
cd "$W"

fail() {
  echo "  [FAIL] $1"
  exit 1
}

"$PY" "$HERE/make_flash.py" --flash flash.bin --base "$HERE/base.tflite" >/dev/null

# base -> target activates slot 1; target -> base activates slot 0.
for step in "base target 1" "target base 0"; do
  read -r from to slot <<<"$step"
  "$PY" "$ROOT/cli/tinymldelta_patchgen.py" "$HERE/$from.tflite" "$HERE/$to.tflite" patch.tmd \
    >/dev/null
  ${RUNNER:-} "$HERE/demo_apply" flash.bin patch.tmd >apply.log 2>&1 ||
    { cat apply.log; fail "apply $from -> $to"; }
  [ "$(cat active_slot.txt)" = "$slot" ] || fail "marker is not $slot after $from -> $to"
  [ ! -e active_slot.txt.tmp ] || fail "temporary marker left behind after $from -> $to"
  "$PY" - "$slot" "$SLOT_BYTES" "$HERE/$to.tflite" <<'PY' || fail "slot $slot does not hold $to"
import sys
slot, size, want = int(sys.argv[1]), int(sys.argv[2]), open(sys.argv[3], "rb").read()
flash = open("flash.bin", "rb").read()
sys.exit(flash[slot * size : slot * size + len(want)] != want)
PY
  echo "  [PASS] $from -> $to: slot $slot active and holds $to.tflite"
done
echo "POSIX port self-test OK"
