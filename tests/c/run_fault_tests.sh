#!/usr/bin/env bash
# Adversarial tests of the C core on the NOR-flash test port
# (fault_harness.cpp): every single-bit flip and every truncation of valid
# COPY/ADD patches, as sent and with the trailer CRC recomputed, and power loss
# during every erase, program and slot flip, with the call not done and torn,
# followed by a restart. The core is built with its default features plus LZ4.
#
# Honors CC, CXX, CFLAGS, CXXFLAGS and the warning flags (see common.sh), PY,
# BUILD_DIR (keeps objects and coverage data) and RUNNER, which wraps the
# harness (for example valgrind).
# License: Apache-2.0
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../.." && pwd)"
# shellcheck source=common.sh
. "$HERE/common.sh"
PY="${PY:-python3}"
SLOT=16384

if [ -n "${BUILD_DIR:-}" ]; then
  WORK="$BUILD_DIR/fault"; mkdir -p "$WORK"
else
  WORK="$(mktemp -d)"; trap 'rm -rf "$WORK"' EXIT
fi

INC="-I$ROOT/runtime/include -I$HERE/ports -I$HERE"
FEATS="-DTMD_TEST_PORT_NOR -DTMD_FEAT_LZ4TINY=1"
echo "[build] core with the default features and LZ4 + fault harness on the NOR-flash port"
# shellcheck disable=SC2086  # flag lists are intentionally word-split
$CC $CFLAGS $TMD_STD_CFLAGS $TMD_WARN_CFLAGS $FEATS $INC \
  -c "$ROOT/runtime/src/tinymldelta_core.c" -o "$WORK/core.o"
# shellcheck disable=SC2086
$CXX $CXXFLAGS $TMD_STD_CXXFLAGS $TMD_WARN_CXXFLAGS $FEATS $INC \
  -c "$HERE/fault_harness.cpp" -o "$WORK/harness.o"
# shellcheck disable=SC2086
$CXX $CXXFLAGS "$WORK/core.o" "$WORK/harness.o" -o "$WORK/fault_harness"

pass=0
fail=0
# check <label> <fault_harness args...>
check() {
  local label=$1
  shift
  if ${RUNNER:-} "$WORK/fault_harness" "$@" >"$WORK/out.log" 2>"$WORK/err.log"; then
    echo "  [PASS] $label: $(cut -d: -f2- "$WORK/out.log" | sed 's/^ //')"
    pass=$((pass + 1))
  else
    echo "  [FAIL] $label"
    cat "$WORK/out.log" "$WORK/err.log" | tail -n 8 | sed 's/^/         /'
    fail=$((fail + 1))
  fi
}

# Small cases, so that every bit of each patch can be flipped. Seeds are fixed.
"$PY" - "$WORK" <<'PY'
import random, sys
W = sys.argv[1]
def rnd(n, s): r = random.Random(s); return bytes(r.randrange(256) for _ in range(n))
def save(name, base, target):
    open(f"{W}/{name}.base", "wb").write(bytes(base))
    open(f"{W}/{name}.target", "wb").write(bytes(target))
# COPY records and RAW and RLE ADD records: scattered edits, an insertion, a
# zero run and a deletion.
base = rnd(3000, 41)
t = bytearray(base)
r = random.Random(42)
for _ in range(12): t[r.randrange(len(t))] ^= 0x5A
t[2000:2300] = bytes(300)
t = t[:1000] + rnd(40, 43) + t[1000:2500] + t[2550:]
save("edits", base, t)
# A compressible new region, for LZ4 ADD records.
t = bytearray(base)
t[500:2100] = (b"weights:" + bytes(range(24))) * 50
save("lz4", base, t)
# A target longer than the base.
save("growth", base, base + rnd(500, 44))
PY
cp "$ROOT/examples/posix/base.tflite" "$WORK/tflite.base"
cp "$ROOT/examples/posix/target.tflite" "$WORK/tflite.target"

PATCHGEN="$ROOT/cli/tinymldelta_patchgen.py"
patchgen() { "$PY" "$PATCHGEN" "$@" --algo crc32 >/dev/null; }
# Explicit metadata, so that flips also reach the metadata TLVs.
META="--req-arena 4096 --tflm-abi 3 --opset-hash 0x1234abcd --io-hash 0x5678"
# shellcheck disable=SC2086
patchgen "$WORK/edits.base" "$WORK/edits.target" "$WORK/edits.tmd" $META
patchgen "$WORK/growth.base" "$WORK/growth.target" "$WORK/growth.tmd"
# With the tflite package PatchGen derives the model's metadata.
patchgen "$WORK/tflite.base" "$WORK/tflite.target" "$WORK/tflite.tmd"
CASES="edits growth tflite"
if "$PY" -c "import lz4" >/dev/null 2>&1; then
  patchgen "$WORK/lz4.base" "$WORK/lz4.target" "$WORK/lz4.tmd" --lz4 --lz4-window 4096
  CASES="$CASES lz4"
else
  echo "  [skip] lz4 case: the lz4 package is not installed"
fi

for c in $CASES; do
  files=("$WORK/$c.base" "$WORK/$c.tmd" "$WORK/$c.target" "$SLOT")
  echo "[corruption] $c ($(wc -c <"$WORK/$c.tmd" | tr -d ' ') byte patch)"
  for mode in bit-flips bit-flips-recrc truncations truncations-recrc; do
    check "$c $mode" "$mode" --write-block 8 "${files[@]}"
  done
  echo "[power-fail] $c"
  check "$c power-fail, write block 1" power-fail "${files[@]}"
  check "$c power-fail, write block 8" power-fail --write-block 8 "${files[@]}"
  check "$c power-fail, write block 8, older model in the inactive slot" power-fail \
    --write-block 8 --old "$WORK/growth.target" "${files[@]}"
  check "$c power-fail, lenient" power-fail --lenient "${files[@]}"
done

echo
echo "$pass passed, $fail failed"
if [ "$fail" -eq 0 ]; then echo "OK"; else echo "FAIL"; fi
[ "$fail" -eq 0 ]
