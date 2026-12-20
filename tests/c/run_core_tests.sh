#!/usr/bin/env bash
# Integration test: drive the real TinyMLDelta C core over several base->target
# cases (TF-free). Each case is generated, turned into a patch by PatchGen and
# applied through core_apply_harness.cpp on a test port; the result must equal
# the target byte-for-byte. Each case runs as a COPY/ADD patch (PatchGen's
# default) on the NOR-flash port built with the core's default features and on
# the RAM port, and as positional chunks on the RAM port. The COPY/ADD patches
# are also applied with tmd_apply() from a staged source that returns them in
# pieces of 1, 7 and 1025 bytes. Negative cases must be rejected with the
# expected status, leaving the active slot as it was (the harness checks that).
#
# Honors CC, CXX, CFLAGS, CXXFLAGS and the warning flags (see common.sh), PY,
# and RUNNER, which wraps the apply binary (for example valgrind).
# License: Apache-2.0
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../.." && pwd)"
# shellcheck source=common.sh
. "$HERE/common.sh"
PY="${PY:-python3}"
SLOT=262144

# Persistent build dir (BUILD_DIR) keeps object + gcov data for the coverage job;
# otherwise use a temp dir that is cleaned on exit.
if [ -n "${BUILD_DIR:-}" ]; then
  WORK="$BUILD_DIR"; mkdir -p "$WORK"
else
  WORK="$(mktemp -d)"; trap 'rm -rf "$WORK"' EXIT
fi

INC="-I$ROOT/runtime/include -I$HERE/ports"

# Every binary links the core with LZ4 on. Otherwise nor has the core's default
# features, as a NOR port builds it (COPY/ADD, positional chunks compiled out);
# the others add positional chunks, logging, no CRC32, required metadata, a
# 7-byte patch read buffer, signature verification, the operator check, or
# (rampos) no COPY/ADD.
FEATS="-DTMD_FEAT_LZ4TINY=1"
build() {  # build <name> <extra -D flags...>: core + harness -> $WORK/<name>/core_apply
  local name=$1
  shift
  mkdir -p "$WORK/$name"
  # shellcheck disable=SC2086  # flag lists are intentionally word-split
  $CC $CFLAGS $TMD_STD_CFLAGS $TMD_WARN_CFLAGS $FEATS "$@" $INC \
    -c "$ROOT/runtime/src/tinymldelta_core.c" -o "$WORK/$name/core.o"
  # shellcheck disable=SC2086
  $CXX $CXXFLAGS $TMD_STD_CXXFLAGS $TMD_WARN_CXXFLAGS $FEATS "$@" $INC \
    -c "$HERE/core_apply_harness.cpp" -o "$WORK/$name/harness.o"
  # shellcheck disable=SC2086
  $CXX $CXXFLAGS "$WORK/$name/core.o" "$WORK/$name/harness.o" -o "$WORK/$name/core_apply"
}
echo "[build] core + harness: NOR-flash port with the default features; RAM port with positional"
echo "        chunks and logging; NOR-flash port with positional chunks; RAM port with positional"
echo "        chunks and CRC32 compiled out; RAM port with positional chunks only (no COPY/ADD);"
echo "        NOR-flash port that requires the REQ_ARENA_BYTES and TFLM_ABI metadata; NOR-flash"
echo "        port with a 7-byte patch read buffer; NOR-flash port with signature verification;"
echo "        NOR-flash port with the operator check"
build nor -DTMD_TEST_PORT_NOR
build ram -DTMD_FEAT_LOG=1 -DTMD_FEAT_LEGACY_CHUNKS=1
build norlegacy -DTMD_TEST_PORT_NOR -DTMD_FEAT_LEGACY_CHUNKS=1
build nocheck -DTMD_USE_CRC32=0 -DTMD_NO_CHECK=1 -DTMD_FEAT_LEGACY_CHUNKS=1
build rampos -DTMD_FEAT_COPYADD=0 -DTMD_FEAT_LEGACY_CHUNKS=1
build norreq -DTMD_TEST_PORT_NOR -DTMD_REQUIRE_META=0x06
build norread7 -DTMD_TEST_PORT_NOR -DTMD_READ_SZ=7
build norsig -DTMD_TEST_PORT_NOR -DTMD_FEAT_VERIFY_SIG=1
build norops -DTMD_TEST_PORT_NOR -DTMD_FEAT_OPSET_LIST=1

pass=0
fail=0

echo "[build] integrity options the core does not implement do not compile"
# A build with one of them would check nothing: no SHA-256 or AES-CMAC code
# exists, and the whole-patch CRC needs CRC32.
for opt in TMD_USE_SHA256 TMD_USE_CMAC_CRC; do
  # shellcheck disable=SC2086
  if $CC $CFLAGS $TMD_STD_CFLAGS $FEATS -DTMD_USE_CRC32=0 "-D$opt=1" $INC \
    -c "$ROOT/runtime/src/tinymldelta_core.c" -o "$WORK/refused.o" 2>"$WORK/refused.log"; then
    echo "  [FAIL] $opt compiled"
    fail=$((fail + 1))
  elif ! grep -q "not implemented" "$WORK/refused.log"; then
    echo "  [FAIL] $opt failed to compile for another reason:"
    sed 's/^/         /' "$WORK/refused.log" | head -n 5
    fail=$((fail + 1))
  else
    echo "  [PASS] $opt is refused"
    pass=$((pass + 1))
  fi
done
echo "[build] a required operator list compiles only with the operator check"
# Without TMD_FEAT_OPSET_LIST the core skips the OPSET_LIST tag, so requiring
# it (TMD_REQUIRE_META bit 0x80) would pass a patch whose operators nothing
# checked.
# shellcheck disable=SC2086
if $CC $CFLAGS $TMD_STD_CFLAGS $FEATS -DTMD_REQUIRE_META=0x80 $INC \
  -c "$ROOT/runtime/src/tinymldelta_core.c" -o "$WORK/refused.o" 2>"$WORK/refused.log"; then
  echo "  [FAIL] TMD_REQUIRE_META=0x80 compiled without TMD_FEAT_OPSET_LIST"
  fail=$((fail + 1))
elif ! grep -q "TMD_FEAT_OPSET_LIST" "$WORK/refused.log"; then
  echo "  [FAIL] TMD_REQUIRE_META=0x80 failed to compile for another reason:"
  sed 's/^/         /' "$WORK/refused.log" | head -n 5
  fail=$((fail + 1))
else
  echo "  [PASS] TMD_REQUIRE_META=0x80 is refused without TMD_FEAT_OPSET_LIST"
  pass=$((pass + 1))
fi
# shellcheck disable=SC2086
if $CC $CFLAGS $TMD_STD_CFLAGS $FEATS -DTMD_REQUIRE_META=0x80 -DTMD_FEAT_OPSET_LIST=1 $INC \
  -c "$ROOT/runtime/src/tinymldelta_core.c" -o "$WORK/refused.o" 2>"$WORK/refused.log"; then
  echo "  [PASS] TMD_REQUIRE_META=0x80 compiles with TMD_FEAT_OPSET_LIST"
  pass=$((pass + 1))
else
  echo "  [FAIL] TMD_REQUIRE_META=0x80 with TMD_FEAT_OPSET_LIST did not compile:"
  sed 's/^/         /' "$WORK/refused.log" | head -n 5
  fail=$((fail + 1))
fi

# check <label> <binary> <expected-output-or-empty> <harness args...>
# Runs the harness (which checks the status and the slot invariants itself) and,
# for a successful apply, compares its output with the expected target. The
# core's log goes to a file and is shown only when the case fails.
check() {
  local label=$1 bin=$2 want=$3
  shift 3
  rm -f "$WORK/out.bin"
  local why=""
  if ! ${RUNNER:-} "$WORK/$bin/core_apply" "$@" 2>"$WORK/stderr.log"; then
    why="$({ grep -v '^\[TMD\]' "$WORK/stderr.log" || true; } | tail -n 5)"
    [ -n "$why" ] || why="harness failed; see the core log"
  elif [ -n "$want" ] && ! cmp -s "$WORK/out.bin" "$want"; then
    why="output differs from the expected target"
  fi
  if [ -z "$why" ]; then
    echo "  [PASS] $label"
    pass=$((pass + 1))
  else
    echo "  [FAIL] $label"
    echo "$why" | sed 's/^/         /'
    fail=$((fail + 1))
  fi
}

gen() {  # gen <kind> <base.bin> <target.bin>
  "$PY" - "$1" "$2" "$3" <<'PY'
import sys, random
kind, bp, tp = sys.argv[1], sys.argv[2], sys.argv[3]
def rnd(n,s): r=random.Random(s); return bytes(r.randrange(256) for _ in range(n))
if kind == "identical":
    base = rnd(4000, 1); target = base
elif kind == "scattered":
    base = bytearray(rnd(8000, 2)); target = bytearray(base)
    r2 = random.Random(16)
    for _ in range(150): target[r2.randrange(len(target))] ^= 0xFF
    base, target = bytes(base), bytes(target)
elif kind == "growth":
    base = rnd(4000, 3); target = base + rnd(1200, 4)
elif kind == "shrink":
    base = rnd(4000, 5); target = base[:2500]
elif kind == "rle":
    base = rnd(6000, 6); target = bytearray(base); target[1000:3000] = b"\x00"*2000
    base, target = bytes(base), bytes(target)
elif kind == "large":
    base = bytes(200000); target = bytearray(base)
    for i in range(5000, 180000): target[i] = 0xAB
    base, target = bytes(base), bytes(target)
elif kind == "lz4":
    base = rnd(6000, 7); target = bytearray(base)
    target[1000:4500] = b"\x00"*3500
    target[5000:5800] = (b"ABCD"*200)[:800]
    base, target = bytes(base), bytes(target)
elif kind == "copyadd_basic":
    base = bytearray(rnd(8000, 8)); target = bytearray(base)
    r2 = random.Random(15)
    for _ in range(60): target[r2.randrange(len(target))] ^= 0xFF
    base, target = bytes(base), bytes(target)
elif kind == "copyadd_shift":
    base = rnd(20000, 9); target = base[:8000] + rnd(100, 10) + base[8000:]
else:
    raise SystemExit("unknown kind "+kind)
open(bp,"wb").write(base); open(tp,"wb").write(target)
PY
}

PATCHGEN="$ROOT/cli/tinymldelta_patchgen.py"
patchgen() { "$PY" "$PATCHGEN" "$@" --algo crc32 >/dev/null; }
KINDS="identical scattered growth shrink rle large copyadd_basic copyadd_shift"
HAVE_LZ4=0
if "$PY" -c "import lz4" >/dev/null 2>&1; then KINDS="$KINDS lz4"; HAVE_LZ4=1; fi
B="$WORK/base.bin" T="$WORK/target.bin" O="$WORK/out.bin"
WRITE_BLOCKS="1 4 8"
# Staged sources: each read returns at most this many bytes. 1025 is one more
# than the core's default scratch buffer (TMD_SCRATCH_SZ).
PIECES="1 7 1025"
# An older model left in the inactive slot, as it is for every update after
# the first. Larger than most cases so stale bytes remain past their end.
"$PY" -c 'import random, sys; r = random.Random(31); open(sys.argv[1], "wb").write(bytes(r.randrange(256) for _ in range(20000)))' "$WORK/old.bin"

echo "[cases] COPY/ADD (PatchGen's default) on the NOR port, from memory and staged in pieces, and on"
echo "        the RAM port, also with CRC32 compiled out; positional chunks on the RAM port"
for kind in $KINDS; do
  gen "$kind" "$B" "$T"
  # ADD payloads are RAW or RLE, and with --lz4 also LZ4 (when the lz4
  # package is installed: PatchGen refuses --lz4 without it).
  patchgen "$B" "$T" "$WORK/ca.tmd"
  for wb in $WRITE_BLOCKS; do
    check "$kind (nor, write block $wb)" nor "$T" --write-block "$wb" \
      "$B" "$WORK/ca.tmd" "$O" "$SLOT"
  done
  for piece in $PIECES; do
    check "$kind, staged in pieces of $piece (nor, write block 8)" nor "$T" --write-block 8 \
      --source "staged:$piece" "$B" "$WORK/ca.tmd" "$O" "$SLOT"
  done
  if [ "$HAVE_LZ4" = 1 ]; then
    patchgen "$B" "$T" "$WORK/calz4.tmd" --lz4 --lz4-window 4096
    check "$kind with lz4 over an older model (nor, write block 8)" nor "$T" --write-block 8 \
      --old "$WORK/old.bin" "$B" "$WORK/calz4.tmd" "$O" "$SLOT"
    check "$kind with lz4, staged in pieces of 7 (nor, write block 8)" nor "$T" --write-block 8 \
      --source staged:7 --old "$WORK/old.bin" "$B" "$WORK/calz4.tmd" "$O" "$SLOT"
    check "$kind with lz4 (nor, 7-byte read buffer)" norread7 "$T" "$B" "$WORK/calz4.tmd" "$O" "$SLOT"
  fi
  check "$kind (ram)" ram "$T" "$B" "$WORK/ca.tmd" "$O" "$SLOT"
  check "$kind (ram, crc32 compiled out)" nocheck "$T" "$B" "$WORK/ca.tmd" "$O" "$SLOT"
  # Positional chunks rewrite bytes in place, so they need RAM-like storage.
  case "$kind" in
    lz4) EXTRA="--lz4 --lz4-window 4096" ;;
    *)   EXTRA="" ;;
  esac
  # shellcheck disable=SC2086
  patchgen "$B" "$T" "$WORK/pos.tmd" --format positional $EXTRA
  check "$kind positional (ram)" ram "$T" "$B" "$WORK/pos.tmd" "$O" "$SLOT"
  # The patch carries chunk CRCs; a build without CRC32 must skip them.
  check "$kind positional (ram, crc32 compiled out)" nocheck "$T" "$B" "$WORK/pos.tmd" "$O" "$SLOT"
done

# baseA -> targetA -> target2 for the update sequence; baseB has baseA's length
# but different content.
"$PY" - "$WORK" <<'PY'
import sys, random
W = sys.argv[1]
def rnd(n, s): r = random.Random(s); return bytes(r.randrange(256) for _ in range(n))
baseA, baseB = rnd(8000, 21), rnd(8000, 22)
target = bytearray(baseA)
for i in range(100, 300): target[i] ^= 0xAA
target2 = target[:5000] + rnd(300, 23) + target[5000:]
open(W + "/baseA.bin", "wb").write(baseA)
open(W + "/baseB.bin", "wb").write(baseB)
open(W + "/targetA.bin", "wb").write(bytes(target))
open(W + "/target2.bin", "wb").write(bytes(target2))
PY
patchgen "$WORK/baseA.bin" "$WORK/targetA.bin" "$WORK/patchA.tmd"
patchgen "$WORK/targetA.bin" "$WORK/target2.bin" "$WORK/patch2.tmd"
patchgen "$WORK/baseA.bin" "$WORK/targetA.bin" "$WORK/patchA_pos.tmd" --format positional

echo "[sequence] two updates in a row; the second builds into the slot that holds the base"
for wb in $WRITE_BLOCKS; do
  check "baseA -> targetA -> target2 (nor, write block $wb)" nor "$WORK/target2.bin" \
    --write-block "$wb" --then "$WORK/patch2.tmd" "$WORK/baseA.bin" "$WORK/patchA.tmd" "$O" "$SLOT"
done
check "baseA -> targetA -> target2, staged in pieces of 7 (nor, write block 8)" nor \
  "$WORK/target2.bin" --write-block 8 --source staged:7 --then "$WORK/patch2.tmd" \
  "$WORK/baseA.bin" "$WORK/patchA.tmd" "$O" "$SLOT"

echo "[negative] rejected, active slot unchanged"
# A patch built for baseA must be rejected on a different baseB (base digest).
check "wrong base (nor)" nor "" --expect INTEGRITY --no-writes \
  "$WORK/baseB.bin" "$WORK/patchA.tmd" "$O" "$SLOT"
check "wrong base, staged in pieces of 7 (nor)" nor "" --expect INTEGRITY --no-writes \
  --source staged:7 "$WORK/baseB.bin" "$WORK/patchA.tmd" "$O" "$SLOT"
check "wrong base, positional (ram)" ram "" --expect INTEGRITY \
  "$WORK/baseB.bin" "$WORK/patchA_pos.tmd" "$O" "$SLOT"

# Metadata within the firmware's limits applies; over them the guardrail
# rejects the patch before anything is written.
patchgen "$WORK/baseA.bin" "$WORK/targetA.bin" "$WORK/meta_ok.tmd" --req-arena 4096
patchgen "$WORK/baseA.bin" "$WORK/targetA.bin" "$WORK/meta_big.tmd" --req-arena 1000000
check "metadata within limits (nor, write block 8)" nor "$WORK/targetA.bin" \
  --write-block 8 "$WORK/baseA.bin" "$WORK/meta_ok.tmd" "$O" "$SLOT"
check "guardrail (nor)" nor "" --expect GUARDRAIL --no-writes \
  "$WORK/baseA.bin" "$WORK/meta_big.tmd" "$O" "$SLOT"
check "guardrail, staged in pieces of 7 (nor)" nor "" --expect GUARDRAIL --no-writes \
  --source staged:7 "$WORK/baseA.bin" "$WORK/meta_big.tmd" "$O" "$SLOT"
check "metadata within limits, staged in pieces of 1 (nor)" nor "$WORK/targetA.bin" \
  --source staged:1 "$WORK/baseA.bin" "$WORK/meta_ok.tmd" "$O" "$SLOT"
# TFLM_ABI carries the model's TFLite schema version, 3 for every current
# converter; the default firmware loads it and nothing newer.
patchgen "$WORK/baseA.bin" "$WORK/targetA.bin" "$WORK/meta_abi3.tmd" --tflm-abi 3
patchgen "$WORK/baseA.bin" "$WORK/targetA.bin" "$WORK/meta_abi4.tmd" --tflm-abi 4
check "tflite schema version 3, default firmware (nor)" nor "$WORK/targetA.bin" \
  "$WORK/baseA.bin" "$WORK/meta_abi3.tmd" "$O" "$SLOT"
check "tflite schema version 4, default firmware (nor)" nor "" --expect GUARDRAIL --no-writes \
  "$WORK/baseA.bin" "$WORK/meta_abi4.tmd" "$O" "$SLOT"
# Firmware that requires tags (TMD_REQUIRE_META 0x06: REQ_ARENA_BYTES and
# TFLM_ABI) rejects a patch missing either before anything is written.
patchgen "$WORK/baseA.bin" "$WORK/targetA.bin" "$WORK/meta_req.tmd" --req-arena 4096 --tflm-abi 3
check "required metadata present (nor)" norreq "$WORK/targetA.bin" \
  "$WORK/baseA.bin" "$WORK/meta_req.tmd" "$O" "$SLOT"
check "required metadata, no metadata (nor)" norreq "" --expect GUARDRAIL --no-writes \
  "$WORK/baseA.bin" "$WORK/patchA.tmd" "$O" "$SLOT"
check "required metadata, TFLM_ABI missing (nor)" norreq "" --expect GUARDRAIL --no-writes \
  "$WORK/baseA.bin" "$WORK/meta_ok.tmd" "$O" "$SLOT"
check "required metadata, REQ_ARENA_BYTES missing (nor)" norreq "" --expect GUARDRAIL \
  --no-writes "$WORK/baseA.bin" "$WORK/meta_abi3.tmd" "$O" "$SLOT"
# PatchGen's default output for a TFLite model carries the metadata it derives
# (with the tflite package), which the default firmware accepts, and so does
# firmware that requires the arena and ABI tags.
MB="$ROOT/examples/posix/base.tflite" MT="$ROOT/examples/posix/target.tflite"
patchgen "$MB" "$MT" "$WORK/model.tmd"
check "tflite model, default patch (nor)" nor "$MT" "$MB" "$WORK/model.tmd" "$O" "$SLOT"
if "$PY" -c "import tflite" >/dev/null 2>&1; then
  check "tflite model, default patch, required metadata (nor)" norreq "$MT" \
    "$MB" "$WORK/model.tmd" "$O" "$SLOT"
else
  echo "  [skip] tflite model with required metadata: the tflite package is not installed"
fi

# Formats the build does not apply are refused before anything is written.
"$PY" "$HERE/craft_patch.py" copyadd-old "$WORK/baseA.bin" "$WORK/bad.tmd" "$SLOT"
check "old copy/add patch, no longer applied (nor)" nor "" --expect UNSUPPORTED --no-writes \
  "$WORK/baseA.bin" "$WORK/bad.tmd" "$O" "$SLOT"
check "old copy/add patch, no longer applied (ram)" ram "" --expect UNSUPPORTED \
  "$WORK/baseA.bin" "$WORK/bad.tmd" "$O" "$SLOT"
check "COPY/ADD patch, copy/add compiled out (ram)" rampos "" --expect UNSUPPORTED \
  "$WORK/baseA.bin" "$WORK/patchA.tmd" "$O" "$SLOT"
check "positional patch, positional only (ram)" rampos "$WORK/targetA.bin" \
  "$WORK/baseA.bin" "$WORK/patchA_pos.tmd" "$O" "$SLOT"
# tmd_apply() applies COPY/ADD patches only: positional chunks are read from
# memory.
check "positional patch, staged (nor, positional chunks compiled in)" norlegacy "" \
  --expect UNSUPPORTED --no-writes --source staged:7 \
  "$WORK/baseA.bin" "$WORK/patchA_pos.tmd" "$O" "$SLOT"

echo "[signature] TMD_FEAT_VERIFY_SIG with the test port's stand-in verifier"
# The port's verify_patch() takes the patch in memory, so a staged patch is
# refused (fail closed) until a verifier reads through the source.
check "signature check, from memory (nor)" norsig "$WORK/targetA.bin" \
  "$WORK/baseA.bin" "$WORK/patchA.tmd" "$O" "$SLOT"
check "signature check, staged: refused (nor)" norsig "" --expect SIGNATURE --no-writes \
  --source staged:7 "$WORK/baseA.bin" "$WORK/patchA.tmd" "$O" "$SLOT"

echo "[operators] TMD_FEAT_OPSET_LIST with the test port's stand-in check"
# The port runs CONV_2D (3) up to version 5 and FULLY_CONNECTED (9) up to 12
# (ports/tmd_port_nor.h). A refused list is refused before anything is written.
patchgen "$WORK/baseA.bin" "$WORK/targetA.bin" "$WORK/ops_ok.tmd" --opset-list 3:5,9:12
patchgen "$WORK/baseA.bin" "$WORK/targetA.bin" "$WORK/ops_more.tmd" --opset-list 3:1,9:1,22:1
patchgen "$WORK/baseA.bin" "$WORK/targetA.bin" "$WORK/ops_new.tmd" --opset-list 3:5,9:13
check "operators the firmware runs (nor, write block 8)" norops "$WORK/targetA.bin" \
  --write-block 8 "$WORK/baseA.bin" "$WORK/ops_ok.tmd" "$O" "$SLOT"
check "operators the firmware runs, staged in pieces of 1 (nor)" norops "$WORK/targetA.bin" \
  --source staged:1 "$WORK/baseA.bin" "$WORK/ops_ok.tmd" "$O" "$SLOT"
check "an operator the firmware lacks (nor)" norops "" --expect GUARDRAIL --no-writes \
  "$WORK/baseA.bin" "$WORK/ops_more.tmd" "$O" "$SLOT"
check "an operator the firmware lacks, staged in pieces of 7 (nor)" norops "" \
  --expect GUARDRAIL --no-writes --source staged:7 "$WORK/baseA.bin" "$WORK/ops_more.tmd" \
  "$O" "$SLOT"
check "an operator version newer than the firmware's (nor)" norops "" --expect GUARDRAIL \
  --no-writes "$WORK/baseA.bin" "$WORK/ops_new.tmd" "$O" "$SLOT"
check "an operator list, check compiled out: skipped (nor)" nor "$WORK/targetA.bin" \
  "$WORK/baseA.bin" "$WORK/ops_more.tmd" "$O" "$SLOT"

echo "[malformed] crafted COPY/ADD patches (nor)"
# Crafted patches (craft_patch.py ca-*). Header, length and whole-patch CRC
# problems are found before the slot is erased; record problems are found
# during the build, which leaves the active slot as it was.
# Each runs from memory and from a source staged in pieces of 7 bytes.
SOURCES="memory staged:7"
for c in ca-encodings ca-lz4-window ca-meta-unknown; do
  "$PY" "$HERE/craft_patch.py" "$c" "$WORK/baseA.bin" "$WORK/bad.tmd" "$SLOT"
  for src in $SOURCES; do
    check "$c (nor, $src)" nor "$WORK/baseA.bin" --source "$src" \
      "$WORK/baseA.bin" "$WORK/bad.tmd" "$O" "$SLOT"
  done
done
for c in ca-patch-crc:INTEGRITY ca-short:HDR ca-reserved-flag:UNSUPPORTED ca-algo:UNSUPPORTED \
  ca-meta-len:HDR ca-meta-wrong-len:HDR ca-meta-duplicate:HDR ca-meta-truncated:HDR \
  ca-target-too-big:PARAM ca-base-too-big:PARAM; do
  "$PY" "$HERE/craft_patch.py" "${c%%:*}" "$WORK/baseA.bin" "$WORK/bad.tmd" "$SLOT"
  for src in $SOURCES; do
    check "${c%%:*} (nor, $src)" nor "" --expect "${c#*:}" --no-writes --source "$src" \
      "$WORK/baseA.bin" "$WORK/bad.tmd" "$O" "$SLOT"
  done
done
# base_len bounds every COPY, so it must fit the slot in every build, not only
# where the base digest is checked.
"$PY" "$HERE/craft_patch.py" ca-base-too-big "$WORK/baseA.bin" "$WORK/bad.tmd" "$SLOT"
check "ca-base-too-big (ram, crc32 compiled out)" nocheck "" --expect PARAM \
  "$WORK/baseA.bin" "$WORK/bad.tmd" "$O" "$SLOT"
# ADD records that run past target_len when it equals the slot size, as the
# second update, so a write past slot A's end would land in slot B, the active
# slot. Then LZ4 lengths that wrap a 32-bit sum (16.8 MB patches).
patchgen "$WORK/baseA.bin" "$WORK/targetA.bin" "$WORK/patchA_ca.tmd" --format copyadd
for c in ca-raw-past-target ca-rle-past-target ca-lz4-past-target; do
  "$PY" "$HERE/craft_patch.py" "$c" "$WORK/targetA.bin" "$WORK/bad.tmd" "$SLOT"
  for src in $SOURCES; do
    check "$c, second update (nor, $src)" nor "" --expect PARAM --source "$src" \
      --then "$WORK/bad.tmd" "$WORK/baseA.bin" "$WORK/patchA_ca.tmd" "$O" "$SLOT"
  done
done
for c in ca-lz4-match-wrap ca-lz4-lit-wrap; do
  "$PY" "$HERE/craft_patch.py" "$c" "$WORK/baseA.bin" "$WORK/bad.tmd" "$SLOT"
  for src in $SOURCES; do
    check "$c (nor, $src)" nor "" --expect HDR --source "$src" \
      "$WORK/baseA.bin" "$WORK/bad.tmd" "$O" "$SLOT"
  done
done
rm -f "$WORK/bad.tmd"
for c in ca-varint-overlong:HDR ca-varint-overflow:HDR ca-varint-truncated:HDR \
  ca-missing-record:HDR ca-trailing:HDR ca-unknown-op:HDR ca-unknown-enc:UNSUPPORTED \
  ca-rle-odd:HDR ca-add-past-end:HDR ca-copy-past-base:PARAM ca-copy-wrap:PARAM \
  ca-past-target:PARAM ca-cursor-short:HDR ca-lz4-over-window:HDR ca-target-digest:INTEGRITY; do
  "$PY" "$HERE/craft_patch.py" "${c%%:*}" "$WORK/baseA.bin" "$WORK/bad.tmd" "$SLOT"
  for src in $SOURCES; do
    check "${c%%:*} (nor, $src)" nor "" --expect "${c#*:}" --source "$src" \
      "$WORK/baseA.bin" "$WORK/bad.tmd" "$O" "$SLOT"
  done
done

# Records whose offset + length wraps past 2^32 (craft_patch.py). Without
# overflow-safe checks the RAW, RLE and LZ4 chunks land in the active slot.
for c in raw-wrap:PARAM rle-wrap:PARAM lz4-wrap:PARAM; do
  "$PY" "$HERE/craft_patch.py" "${c%%:*}" "$WORK/baseA.bin" "$WORK/bad.tmd" "$SLOT"
  check "${c%%:*} (ram)" ram "" --expect "${c#*:}" "$WORK/baseA.bin" "$WORK/bad.tmd" "$O" "$SLOT"
done

# A write block that does not divide the write buffer, or the slot address and
# size, cannot keep the padded last block inside the slot: refused. (On the
# RAM port --write-block only sets the block the layout reports.)
check "write block 3 (ram)" ram "" --expect PARAM --write-block 3 \
  "$WORK/baseA.bin" "$WORK/patchA.tmd" "$O" "$SLOT"
check "write block 8, slot of 8n+4 bytes (ram)" ram "" --expect PARAM --write-block 8 \
  "$WORK/baseA.bin" "$WORK/patchA.tmd" "$O" "$((SLOT + 4))"

# The slot is read back and compared with the target digest before the flip.
for c in target-digest:INTEGRITY target-too-big:PARAM; do
  "$PY" "$HERE/craft_patch.py" "${c%%:*}" "$WORK/baseA.bin" "$WORK/bad.tmd" "$SLOT"
  check "${c%%:*} (ram)" ram "" --expect "${c#*:}" "$WORK/baseA.bin" "$WORK/bad.tmd" "$O" "$SLOT"
done

# Positional patches overwrite bytes in place, which NOR flash cannot do. A NOR
# port builds without them, and the core refuses one before writing anything.
check "positional patch, legacy chunks compiled out (nor)" nor "" --expect UNSUPPORTED \
  --no-writes "$WORK/baseA.bin" "$WORK/patchA_pos.tmd" "$O" "$SLOT"
# Compiled in, the write fails, or on lenient (SPI-NOR-like) flash it silently
# corrupts the slot and the target digest check must catch it.
check "positional patch, legacy chunks compiled in (nor)" norlegacy "" --expect FLASH \
  "$WORK/baseA.bin" "$WORK/patchA_pos.tmd" "$O" "$SLOT"
check "positional patch, legacy chunks compiled in, lenient (nor)" norlegacy "" \
  --expect INTEGRITY --lenient "$WORK/baseA.bin" "$WORK/patchA_pos.tmd" "$O" "$SLOT"

# A flash operation that fails part-way through the build.
for op in 1 3; do
  check "flash failure at operation $op (nor)" nor "" --expect FLASH --fail-op "$op" \
    "$WORK/baseA.bin" "$WORK/patchA.tmd" "$O" "$SLOT"
done

echo "[restart] a build that failed part-way, then the same patch again, as after a reset"
# Recovery needs no journal: the active slot was never written, so applying the
# patch again rebuilds the inactive slot from the start (operation 1 is the slot
# erase; later operations leave a partly built slot).
for op in 1 3 6; do
  check "restart after failure at operation $op (nor, write block 8)" nor "$WORK/targetA.bin" \
    --expect FLASH --retry --fail-op "$op" --write-block 8 \
    "$WORK/baseA.bin" "$WORK/patchA.tmd" "$O" "$SLOT"
done

echo "[staged] a staged source whose read fails, then the same patch again"
# With pieces of 1 byte each read returns one byte. The core reads the header,
# then the whole patch for its CRC, then the metadata and records, so read 1
# is in the header, read 100 in the CRC pass (nothing is written by then), and
# a read past one and a half patch lengths in the build.
LEN_A=$(wc -c <"$WORK/patchA.tmd")
for r in 1 100 $((LEN_A * 3 / 2 + 40)); do
  if [ "$r" -le "$LEN_A" ]; then WRITES=--no-writes; else WRITES=--writes; fi
  check "read $r of a staged patch fails (nor, write block 8)" nor "$WORK/targetA.bin" \
    --expect FLASH --retry --fail-read "$r" "$WRITES" --source staged:1 --write-block 8 \
    "$WORK/baseA.bin" "$WORK/patchA.tmd" "$O" "$SLOT"
done

echo
echo "$pass passed, $fail failed"
if [ "$fail" -eq 0 ]; then echo "OK"; else echo "FAIL"; fi
[ "$fail" -eq 0 ]
