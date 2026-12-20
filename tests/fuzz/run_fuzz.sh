#!/usr/bin/env bash
# Fuzz the core's apply entry point (fuzz_apply.cpp) from a seed corpus
# (make_corpus.py).
#
#   tests/fuzz/run_fuzz.sh                 # replay the seeds once; no libFuzzer
#   tests/fuzz/run_fuzz.sh SECONDS         # fuzz for SECONDS with libFuzzer
#
# Replay builds with CC, CXX, CFLAGS and CXXFLAGS (see tests/c/common.sh), so
# SAN=1 tests/run_all.sh replays under ASan and UBSan. Fuzzing needs clang with
# libFuzzer (FUZZ_CC, FUZZ_CXX; default clang, clang++) and builds with
# -fsanitize=fuzzer,address,undefined. FUZZ_DIR keeps the build, the seeds,
# the inputs libFuzzer adds (corpus/) and any crash-* input; otherwise a
# temporary directory is used. PY picks the Python that runs PatchGen.
# License: Apache-2.0
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../.." && pwd)"
# shellcheck source=../c/common.sh
. "$ROOT/tests/c/common.sh"
PY="${PY:-python3}"
FUZZ_SECONDS="${1:-}"

if [ -n "${FUZZ_DIR:-}" ]; then
  WORK="$FUZZ_DIR"; mkdir -p "$WORK"
else
  WORK="$(mktemp -d)"; trap 'rm -rf "$WORK"' EXIT
fi

INC="-I$ROOT/runtime/include -I$ROOT/tests/c/ports -I$ROOT/tests/c"
FEATS="-DTMD_TEST_PORT_NOR -DTMD_FEAT_LZ4TINY=1"
rm -rf "$WORK/seeds"
"$PY" "$HERE/make_corpus.py" "$WORK/seeds"

if [ -z "$FUZZ_SECONDS" ]; then
  echo "[build] fuzz target without libFuzzer, to replay the seeds"
  # shellcheck disable=SC2086  # flag lists are intentionally word-split
  $CC $CFLAGS $TMD_STD_CFLAGS $TMD_WARN_CFLAGS $FEATS $INC \
    -c "$ROOT/runtime/src/tinymldelta_core.c" -o "$WORK/core.o"
  # shellcheck disable=SC2086
  $CXX $CXXFLAGS $TMD_STD_CXXFLAGS $TMD_WARN_CXXFLAGS $FEATS -DTMD_FUZZ_STANDALONE $INC \
    -c "$HERE/fuzz_apply.cpp" -o "$WORK/fuzz.o"
  # shellcheck disable=SC2086
  $CXX $CXXFLAGS "$WORK/core.o" "$WORK/fuzz.o" -o "$WORK/fuzz_apply"
  # The libFuzzer build has no main(); check that it compiles too.
  # shellcheck disable=SC2086
  $CXX $CXXFLAGS $TMD_STD_CXXFLAGS $TMD_WARN_CXXFLAGS $FEATS $INC -fsyntax-only \
    "$HERE/fuzz_apply.cpp"
  ${RUNNER:-} "$WORK/fuzz_apply" "$WORK"/seeds/*
  exit 0
fi

FUZZ_CC="${FUZZ_CC:-clang}"
FUZZ_CXX="${FUZZ_CXX:-clang++}"
SAN="-g -O1 -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=all"
echo "[build] fuzz target with libFuzzer ($FUZZ_CXX)"
# shellcheck disable=SC2086
"$FUZZ_CC" $SAN -fsanitize=fuzzer-no-link $TMD_STD_CFLAGS $TMD_WARN_CFLAGS $FEATS $INC \
  -c "$ROOT/runtime/src/tinymldelta_core.c" -o "$WORK/core.o"
# shellcheck disable=SC2086
"$FUZZ_CXX" $SAN -fsanitize=fuzzer $TMD_STD_CXXFLAGS $TMD_WARN_CXXFLAGS $FEATS $INC \
  "$HERE/fuzz_apply.cpp" "$WORK/core.o" -o "$WORK/fuzz_apply"
mkdir -p "$WORK/corpus"
echo "[fuzz] $FUZZ_SECONDS s from $(find "$WORK/seeds" -type f | wc -l | tr -d ' ') seeds"
"$WORK/fuzz_apply" -max_total_time="$FUZZ_SECONDS" -print_final_stats=1 \
  -artifact_prefix="$WORK/" "$WORK/corpus" "$WORK/seeds"
