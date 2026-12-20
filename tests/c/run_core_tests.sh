#!/usr/bin/env bash
# Integration test: drive the real TinyMLDelta C core over several base->target
# cases (TF-free). Each case is generated, turned into a patch by PatchGen and
# applied through core_apply_harness.cpp on a test port; the result must equal
# the target byte-for-byte. The RAM port runs each case's own patch type, the
# NOR-flash port runs old COPY/ADD and COPY/ADD patches of the same case.
# Negative cases must be
# rejected with the expected status, leaving the active slot as it was (the
# harness checks that).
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

# Every binary links the core with the same features; they differ in the port,
# in whether positional (legacy) chunks are compiled in, and, for nocheck, in
# having CRC32 compiled out.
FEATS="-DTMD_FEAT_LZ4TINY=1 -DTMD_FEAT_COPYADD=1"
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
echo "[build] core + harness: RAM port (logging on), NOR-flash port as a NOR port builds it"
echo "        (positional chunks compiled out), NOR-flash port with positional chunks, RAM port"
echo "        with CRC32 compiled out"
build ram -DTMD_FEAT_LOG=1
build nor -DTMD_TEST_PORT_NOR -DTMD_FEAT_LEGACY_CHUNKS=0
build norlegacy -DTMD_TEST_PORT_NOR -DTMD_FEAT_LEGACY_CHUNKS=1
build nocheck -DTMD_USE_CRC32=0 -DTMD_NO_CHECK=1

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
# An older model left in the inactive slot, as it is for every update after
# the first. Larger than most cases so stale bytes remain past their end.
"$PY" -c 'import random, sys; r = random.Random(31); open(sys.argv[1], "wb").write(bytes(r.randrange(256) for _ in range(20000)))' "$WORK/old.bin"

echo "[cases] own patch type on the RAM port, also with CRC32 compiled out; COPY/ADD on the NOR port;"
echo "        the COPY/ADD format on both"
for kind in $KINDS; do
  gen "$kind" "$B" "$T"
  case "$kind" in
    lz4)        EXTRA="--lz4 --lz4-window 4096" ;;
    copyadd_*)  EXTRA="--copy-add" ;;
    *)          EXTRA="" ;;
  esac
  # shellcheck disable=SC2086
  patchgen "$B" "$T" "$WORK/patch.tmd" $EXTRA
  check "$kind (ram)" ram "$T" "$B" "$WORK/patch.tmd" "$O" "$SLOT"
  # The patch carries chunk CRCs; a build without CRC32 must skip them.
  check "$kind (ram, crc32 compiled out)" nocheck "$T" "$B" "$WORK/patch.tmd" "$O" "$SLOT"
  patchgen "$B" "$T" "$WORK/ca.tmd" --copy-add
  for wb in $WRITE_BLOCKS; do
    check "$kind copy/add (nor, write block $wb)" nor "$T" --write-block "$wb" \
      "$B" "$WORK/ca.tmd" "$O" "$SLOT"
  done
  check "$kind copy/add over an older model (nor, write block 8)" nor "$T" --write-block 8 \
    --old "$WORK/old.bin" "$B" "$WORK/ca.tmd" "$O" "$SLOT"
  # The COPY/ADD format: ADD payloads in RAW or RLE, and with --lz4 also LZ4
  # (when the lz4 package is installed: PatchGen refuses --lz4 without it).
  patchgen "$B" "$T" "$WORK/ca.tmd" --format copyadd
  check "$kind COPY/ADD (ram)" ram "$T" "$B" "$WORK/ca.tmd" "$O" "$SLOT"
  check "$kind COPY/ADD (ram, crc32 compiled out)" nocheck "$T" "$B" "$WORK/ca.tmd" "$O" "$SLOT"
  for wb in $WRITE_BLOCKS; do
    check "$kind COPY/ADD (nor, write block $wb)" nor "$T" --write-block "$wb" \
      "$B" "$WORK/ca.tmd" "$O" "$SLOT"
  done
  if [ "$HAVE_LZ4" = 1 ]; then
    patchgen "$B" "$T" "$WORK/calz4.tmd" --format copyadd --lz4 --lz4-window 4096
    check "$kind COPY/ADD with lz4 over an older model (nor, write block 8)" nor "$T" --write-block 8 \
      --old "$WORK/old.bin" "$B" "$WORK/calz4.tmd" "$O" "$SLOT"
  fi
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
patchgen "$WORK/baseA.bin" "$WORK/targetA.bin" "$WORK/patchA_ca.tmd" --copy-add
patchgen "$WORK/targetA.bin" "$WORK/target2.bin" "$WORK/patch2_ca.tmd" --copy-add

echo "[sequence] two updates in a row; the second builds into the slot that holds the base"
for wb in $WRITE_BLOCKS; do
  check "baseA -> targetA -> target2, copy/add (nor, write block $wb)" nor "$WORK/target2.bin" \
    --write-block "$wb" --then "$WORK/patch2_ca.tmd" "$WORK/baseA.bin" "$WORK/patchA_ca.tmd" "$O" "$SLOT"
done

echo "[negative] rejected, active slot unchanged"
# A patch built for baseA must be rejected on a different baseB (base digest).
check "wrong base (ram)" ram "" --expect INTEGRITY "$WORK/baseB.bin" "$WORK/patchA.tmd" "$O" "$SLOT"
check "wrong base, copy/add (nor)" nor "" --expect INTEGRITY --no-writes \
  "$WORK/baseB.bin" "$WORK/patchA_ca.tmd" "$O" "$SLOT"

# Metadata TLVs reach COPY/ADD patches: within the firmware's limits the patch
# applies; over them the guardrail rejects it before anything is written.
patchgen "$WORK/baseA.bin" "$WORK/targetA.bin" "$WORK/meta_ok.tmd" --copy-add --req-arena 4096
patchgen "$WORK/baseA.bin" "$WORK/targetA.bin" "$WORK/meta_big.tmd" --copy-add --req-arena 1000000
check "copy/add with metadata within limits (nor, write block 8)" nor "$WORK/targetA.bin" \
  --write-block 8 "$WORK/baseA.bin" "$WORK/meta_ok.tmd" "$O" "$SLOT"
check "guardrail, copy/add (nor)" nor "" --expect GUARDRAIL --no-writes \
  "$WORK/baseA.bin" "$WORK/meta_big.tmd" "$O" "$SLOT"

echo "[copyadd] the COPY/ADD format: update sequence, guardrails and malformed patches (nor)"
patchgen "$WORK/baseA.bin" "$WORK/targetA.bin" "$WORK/patchA_ca.tmd" --format copyadd
patchgen "$WORK/targetA.bin" "$WORK/target2.bin" "$WORK/patch2_ca.tmd" --format copyadd
for wb in 1 8; do
  check "baseA -> targetA -> target2, COPY/ADD (nor, write block $wb)" nor "$WORK/target2.bin" \
    --write-block "$wb" --then "$WORK/patch2_ca.tmd" "$WORK/baseA.bin" "$WORK/patchA_ca.tmd" "$O" "$SLOT"
done
check "wrong base, COPY/ADD (nor)" nor "" --expect INTEGRITY --no-writes \
  "$WORK/baseB.bin" "$WORK/patchA_ca.tmd" "$O" "$SLOT"
patchgen "$WORK/baseA.bin" "$WORK/targetA.bin" "$WORK/meta_big_ca.tmd" --format copyadd --req-arena 1000000
check "guardrail, COPY/ADD (nor)" nor "" --expect GUARDRAIL --no-writes \
  "$WORK/baseA.bin" "$WORK/meta_big_ca.tmd" "$O" "$SLOT"
# Crafted patches (craft_patch.py ca-*). Header, length and whole-patch CRC
# problems are found before the slot is erased; record problems are found
# during the build, which leaves the active slot as it was.
for c in ca-encodings ca-lz4-window; do
  "$PY" "$HERE/craft_patch.py" "$c" "$WORK/baseA.bin" "$WORK/bad.tmd" "$SLOT"
  check "$c (nor)" nor "$WORK/baseA.bin" "$WORK/baseA.bin" "$WORK/bad.tmd" "$O" "$SLOT"
done
for c in ca-patch-crc:INTEGRITY ca-short:HDR ca-reserved-flag:UNSUPPORTED ca-algo:UNSUPPORTED \
  ca-meta-len:HDR ca-target-too-big:PARAM ca-base-too-big:PARAM; do
  "$PY" "$HERE/craft_patch.py" "${c%%:*}" "$WORK/baseA.bin" "$WORK/bad.tmd" "$SLOT"
  check "${c%%:*} (nor)" nor "" --expect "${c#*:}" --no-writes \
    "$WORK/baseA.bin" "$WORK/bad.tmd" "$O" "$SLOT"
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
  check "$c, second update (nor)" nor "" --expect PARAM --then "$WORK/bad.tmd" \
    "$WORK/baseA.bin" "$WORK/patchA_ca.tmd" "$O" "$SLOT"
done
for c in ca-lz4-match-wrap ca-lz4-lit-wrap; do
  "$PY" "$HERE/craft_patch.py" "$c" "$WORK/baseA.bin" "$WORK/bad.tmd" "$SLOT"
  check "$c (nor)" nor "" --expect HDR "$WORK/baseA.bin" "$WORK/bad.tmd" "$O" "$SLOT"
done
rm -f "$WORK/bad.tmd"
for c in ca-varint-overlong:HDR ca-varint-overflow:HDR ca-varint-truncated:HDR \
  ca-missing-record:HDR ca-trailing:HDR ca-unknown-op:HDR ca-unknown-enc:UNSUPPORTED \
  ca-rle-odd:HDR ca-add-past-end:HDR ca-copy-past-base:PARAM ca-copy-wrap:PARAM \
  ca-past-target:PARAM ca-cursor-short:HDR ca-lz4-over-window:HDR ca-target-digest:INTEGRITY; do
  "$PY" "$HERE/craft_patch.py" "${c%%:*}" "$WORK/baseA.bin" "$WORK/bad.tmd" "$SLOT"
  check "${c%%:*} (nor)" nor "" --expect "${c#*:}" "$WORK/baseA.bin" "$WORK/bad.tmd" "$O" "$SLOT"
done

# Records whose offset + length wraps past 2^32 (craft_patch.py). Without
# overflow-safe checks the RAW, RLE and LZ4 chunks land in the active slot.
for c in raw-wrap:PARAM rle-wrap:PARAM lz4-wrap:PARAM copy-wrap:PARAM add-wrap:HDR; do
  "$PY" "$HERE/craft_patch.py" "${c%%:*}" "$WORK/baseA.bin" "$WORK/bad.tmd" "$SLOT"
  check "${c%%:*} (ram)" ram "" --expect "${c#*:}" "$WORK/baseA.bin" "$WORK/bad.tmd" "$O" "$SLOT"
done

# COPY/ADD records whose destination runs past the end of the slot. They run
# as the second update, which builds into slot A, so a write past its end
# would land in slot B, the active slot.
for c in copy-past-slot add-past-slot; do
  "$PY" "$HERE/craft_patch.py" "$c" "$WORK/targetA.bin" "$WORK/bad.tmd" "$SLOT"
  for port in ram nor; do
    check "$c, second update ($port)" "$port" "" --expect PARAM --then "$WORK/bad.tmd" \
      "$WORK/baseA.bin" "$WORK/patchA_ca.tmd" "$O" "$SLOT"
  done
done

# A write block that does not divide the write buffer, or the slot address and
# size, cannot keep the padded last block inside the slot: refused. (On the
# RAM port --write-block only sets the block the layout reports.)
check "write block 3 (ram)" ram "" --expect PARAM --write-block 3 \
  "$WORK/baseA.bin" "$WORK/patchA_ca.tmd" "$O" "$SLOT"
check "write block 8, slot of 8n+4 bytes (ram)" ram "" --expect PARAM --write-block 8 \
  "$WORK/baseA.bin" "$WORK/patchA_ca.tmd" "$O" "$((SLOT + 4))"

# The slot is read back and compared with the target digest before the flip.
for c in target-digest:INTEGRITY target-too-big:PARAM; do
  "$PY" "$HERE/craft_patch.py" "${c%%:*}" "$WORK/baseA.bin" "$WORK/bad.tmd" "$SLOT"
  check "${c%%:*} (ram)" ram "" --expect "${c#*:}" "$WORK/baseA.bin" "$WORK/bad.tmd" "$O" "$SLOT"
done
"$PY" "$HERE/craft_patch.py" target-digest-copyadd "$WORK/baseA.bin" "$WORK/bad.tmd" "$SLOT"
check "target-digest, copy/add (nor)" nor "" --expect INTEGRITY \
  "$WORK/baseA.bin" "$WORK/bad.tmd" "$O" "$SLOT"

# Positional patches overwrite bytes in place, which NOR flash cannot do. A NOR
# port builds without them, and the core refuses one before writing anything.
check "positional patch, legacy chunks compiled out (nor)" nor "" --expect UNSUPPORTED \
  --no-writes "$WORK/baseA.bin" "$WORK/patchA.tmd" "$O" "$SLOT"
# Compiled in, the write fails, or on lenient (SPI-NOR-like) flash it silently
# corrupts the slot and the target digest check must catch it.
check "positional patch, legacy chunks compiled in (nor)" norlegacy "" --expect FLASH \
  "$WORK/baseA.bin" "$WORK/patchA.tmd" "$O" "$SLOT"
check "positional patch, legacy chunks compiled in, lenient (nor)" norlegacy "" \
  --expect INTEGRITY --lenient "$WORK/baseA.bin" "$WORK/patchA.tmd" "$O" "$SLOT"

# A flash operation that fails part-way through the build.
for op in 1 3; do
  check "flash failure at operation $op, copy/add (nor)" nor "" --expect FLASH --fail-op "$op" \
    "$WORK/baseA.bin" "$WORK/patchA_ca.tmd" "$O" "$SLOT"
  check "flash failure at operation $op, COPY/ADD (nor)" nor "" --expect FLASH --fail-op "$op" \
    "$WORK/baseA.bin" "$WORK/patchA_ca.tmd" "$O" "$SLOT"
done

echo "[restart] a build that failed part-way, then the same patch again, as after a reset"
# Recovery needs no journal: the active slot was never written, so applying the
# patch again rebuilds the inactive slot from the start (operation 1 is the slot
# erase; later operations leave a partly built slot).
for op in 1 3 6; do
  check "restart after failure at operation $op, copy/add (nor, write block 8)" nor "$WORK/targetA.bin" \
    --expect FLASH --retry --fail-op "$op" --write-block 8 \
    "$WORK/baseA.bin" "$WORK/patchA_ca.tmd" "$O" "$SLOT"
  check "restart after failure at operation $op, COPY/ADD (nor, write block 8)" nor "$WORK/targetA.bin" \
    --expect FLASH --retry --fail-op "$op" --write-block 8 \
    "$WORK/baseA.bin" "$WORK/patchA_ca.tmd" "$O" "$SLOT"
done

echo
echo "$pass passed, $fail failed"
if [ "$fail" -eq 0 ]; then echo "OK"; else echo "FAIL"; fi
[ "$fail" -eq 0 ]
